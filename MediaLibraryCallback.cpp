
/** $VER: MediaLibraryCallback.cpp (2026.12.20) **/

#include "pch.h"

#include <SDK\library_callbacks.h>
#include <SDK\input.h>
#include <SDK\file_lock_manager.h>
#include <SDK\file_info_impl.h>

#include <charconv>
#include <cstring>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#include "MetaDbIndexClient.h"
#include "Resources.h"
#include "Configuration.h"
#include "Statistics.h"
#include "StatisticsManager.h"
#include "Tags.h"

#pragma hdrstop

namespace
{
    /// <summary>
    /// Receives notification when foobar2000 finishes reloading metadata from the physical audio files.
    /// </summary>
    class metadata_reload_completion_t : public completion_notify
    {
    public:
        explicit metadata_reload_completion_t(metadb_handle_list_cref hTracks) : _Tracks(hTracks) { }

        metadata_reload_completion_t(const metadata_reload_completion_t &) = delete;
        metadata_reload_completion_t(metadata_reload_completion_t &&) = delete;

        metadata_reload_completion_t & operator=(const metadata_reload_completion_t &) = delete;
        metadata_reload_completion_t & operator=(metadata_reload_completion_t &&) = delete;

        virtual ~metadata_reload_completion_t() = default;

        void on_completion(unsigned code) override
        {
            if (!core_api::are_services_available())
                return;

            if (code != metadb_io::load_info_success)
            {
                switch (code)
                {
                    case metadb_io::load_info_success:
                        break;

                    case metadb_io::load_info_aborted:
                        console::print(STR_COMPONENT_BASENAME " metadata reload was cancelled.");
                        return;

                    case metadb_io::load_info_errors:
                        console::print(STR_COMPONENT_BASENAME " metadata reload encountered errors.");
                        break;

                    default:
                        console::print(STR_COMPONENT_BASENAME " unexpected metadata reload result: ", code);
                        return;
                }

                return;
            }

            console::print(STR_COMPONENT_BASENAME " metadata reload completed for ", _Tracks.get_count(), " tracks.");

            auto Client = metadb_index_client_t::Instance();

            hash_list_t TracksToRefresh;
            hash_set_t Hashes;

            for (const auto & hTrack : _Tracks)
            {
                metadb_index_hash Hash = 0;

                // Calculate the hash from foobar2000's refreshed cached metadata.
                if (!Client->hashHandle(hTrack, Hash))
                    continue;

                if (!Hashes.emplace(Hash).second)
                    continue;

                TracksToRefresh.add_item(Hash);
            }

            // Notify title-formatting and property providers that statistics should be evaluated again.
            statistics_manager_t::Refresh(TracksToRefresh);

            console::print(STR_COMPONENT_BASENAME " refreshed statistics after metadata reload.");
        }

    private:
        metadb_handle_list _Tracks;
    };

    /// <summary>
    /// Callback service receiving notifications about Media Library content changes.
    /// </summary>
    class media_library_callback_t : public library_callback_v2
    {
    public:
        media_library_callback_t() = default;

        media_library_callback_t(const media_library_callback_t &) = delete;
        media_library_callback_t(media_library_callback_t &&) = delete;

        media_library_callback_t & operator=(const media_library_callback_t &) = delete;
        media_library_callback_t & operator=(media_library_callback_t &&) = delete;

        virtual ~media_library_callback_t()
        {
            _SynchronizationThread.request_stop();

            if (_SynchronizationThread.joinable())
                _SynchronizationThread.join();
        }

        #pragma region library_callback

        /// <summary>
        /// Called when new items are added to the Media Library.
        /// </summary>
        void on_items_added(metadb_handle_list_cref hTracks) final
        {
            if (!library_manager_v5::get()->is_initialized())
                return;

            SynchronizeTracks(hTracks);
        }

        /// <summary>
        /// Called when some items in the Media Library have been modified. The list is sorted by pointer value for convenient matching by binary search.
        /// </summary>
        void on_items_modified(metadb_handle_list_cref hTracks) final
        {
            for (auto && hTrack : hTracks)
                console::print(STR_COMPONENT_BASENAME " is processing modified track \"", hTrack->get_path(), "\"");
        }

        /// <summary>
        /// Called when some items have been removed from the Media Library.
        /// </summary>
        void on_items_removed(metadb_handle_list_cref hTracks) final
        {
            for (auto && hTrack : hTracks)
                console::print(STR_COMPONENT_BASENAME " is processing removed track \"", hTrack->get_path(), "\".");
        }

        #pragma endregion

        #pragma region library_callback_v2

        void on_library_initialized() final
        {
            if (!core_api::are_services_available())
                return;

            console::print(STR_COMPONENT_BASENAME " is collecting media library tracks...");

            // Enumerate the library on the main thread.
            metadb_handle_list hTracks;

            library_manager_v6::get()->get_all_items(hTracks);

            console::print(STR_COMPONENT_BASENAME " is scheduling synchronization of ", hTracks.get_count(), " media library tracks.");

            // Start synchronization in the background. Capture the handles by value so they remain valid after this callback returns.
            std::lock_guard<std::mutex> Lock(_SynchronizationMutex);

            _SynchronizationThread = std::jthread([Tracks = std::move(hTracks)](std::stop_token StopToken) mutable
            {
                if (StopToken.stop_requested())
                    return;

                console::print(STR_COMPONENT_BASENAME " started background media library synchronization.");

                SynchronizeTracks(Tracks, StopToken);

                console::print(STR_COMPONENT_BASENAME " finished background media library synchronization.");
            });
        }

        void on_items_modified_v2(metadb_handle_list_cref, metadb_io_callback_v2_data &) final
        {
        }

        #pragma endregion

    private:
        /// <summary>
        /// 
        /// </summary>
        static void SynchronizeTracks(metadb_handle_list_cref hTracks, std::stop_token StopToken = {}) noexcept
        {
            struct pending_tag_write_t
            {
                metadb_handle_ptr Track;
                metadb_index_hash Hash;
            };

            auto Client = metadb_index_client_t::Instance();
            auto Manager = statistics_manager_t::GetMetaDbIndexManager();

            hash_list_t TracksToRefresh;
            metadb_handle_list TracksToReload;

            std::unordered_set<metadb_handle *> UniqueTracksToReload;
            std::vector<pending_tag_write_t> TracksToWrite;

            auto AddTrackToReload = [&](const metadb_handle_ptr & hTrack)
            {
                if (UniqueTracksToReload.insert(hTrack.get_ptr()).second)
                    TracksToReload += hTrack;
            };

            const auto Now = statistics_manager_t::Now();

            size_t Imported = 0;
            size_t Initialized = 0;
            size_t Preserved = 0;
            size_t Failed = 0;

            for (const auto & hTrack : hTracks)
            {
               if (StopToken.stop_requested())
                    break;

                const auto FilePath     = hTrack->get_path();
                const auto SubSongIndex = hTrack->get_subsong_index();

                try
                {
                    file_info_impl FileInfo;

                    // Read the physical file, bypassing foobar2000's potentially stale metadata cache.
                    {
                        auto Lock = file_lock_manager::get()->acquire_read(FilePath, fb2k::noAbort);

                        input_info_reader::ptr Reader;

                        input_entry::g_open_for_info_read(Reader, nullptr, FilePath, fb2k::noAbort);

                        Reader->get_info(SubSongIndex, FileInfo, fb2k::noAbort);
                    }

                    // Calculate the index hash from freshly read metadata.
                    const auto Hash = Client->transform(FileInfo, hTrack->get_location());

                    // Detect stale cached metadata.
                    if (IsMetadataCacheStale(hTrack, FileInfo, Hash))
                    {
                        AddTrackToReload(hTrack);

                        console::print(STR_COMPONENT_BASENAME " detected stale metadata cache for \"", FilePath, "\".");
                    }

                    auto Statistics = statistics_manager_t::GetStatistics(Hash);

                    const char * Timestamps = FileInfo.meta_get(TagTimestamps, 0);
                    const char * Rating     = FileInfo.meta_get(TagRating, 0);

                    const bool HasTimestamps = Timestamps != nullptr && *Timestamps != '\0';
                    const bool HasRating     = Rating != nullptr && *Rating != '\0';

                    bool Changed = false;
                    bool NeedsWrite = false;
                    bool WasImported = false;
                    bool WasInitialized = false;

                    if (Statistics.Timestamps.empty())
                    {
                        if (HasTimestamps)
                        {
                            // Import timestamps from the physical file.
                            Statistics.SetTimestamps(Timestamps);

                            if (!Statistics.Timestamps.empty())
                            {
                                Changed = true;
                                WasImported = true;
                            }
                        }

                        if (Statistics.Timestamps.empty())
                        {
                            // Neither the database nor the file contains usable timestamps.
                            Statistics.SetAddedTimestamp(Now);

                            Changed = true;
                            NeedsWrite = true;
                            WasInitialized = true;
                        }
                    }

                    if (Statistics.Rating == 0 && HasRating)
                    {
                        uint32_t Value = 0;

                        const auto End = Rating + std::strlen(Rating);
                        const auto Result = std::from_chars(Rating, End, Value);

                        if (Result.ec == std::errc() && Result.ptr == End)
                        {
                            if (Value != 0)
                            {
                                Statistics.Rating = Value;

                                Changed = true;
                                WasImported = true;
                            }
                        }
                        else
                        {
                            console::print(STR_COMPONENT_BASENAME " invalid rating in \"", FilePath, "\".");
                        }
                    }

                    // Preserve existing statistics if nothing changed.
                    if (!Changed)
                    {
                        ++Preserved;
                        continue;
                    }

                    // Update the metadata index.
                    {
                        auto Transaction = Manager->begin_transaction();

                        statistics_manager_t::PutStatistics(Hash, Statistics, Transaction);

                        Transaction->commit();
                    }

                    TracksToRefresh.add_item(Hash);

                    // Schedule tag writing when timestamps were created.
                    if (NeedsWrite)
                        TracksToWrite.push_back({ hTrack, Hash });

                    if (WasImported)
                        ++Imported;

                    if (WasInitialized)
                        ++Initialized;
                }
                catch (const std::exception & e)
                {
                    ++Failed;

                    console::print(STR_COMPONENT_BASENAME " failed to synchronize \"", FilePath, "\": ", e.what());
                }
            }

            // Persist newly initialized timestamps using the hash calculated from freshly read file metadata.
            {
                if (_Configuration._WriteToTags)
                {
                    for (const auto & Item : TracksToWrite)
                    {
                        if (StopToken.stop_requested())
                            break;

                        if (statistics_manager_t::WriteToTags(Item.Track, Item.Hash))
                        {
                            // Only reload metadata after a successful write.
                            AddTrackToReload(Item.Track);
                        }
                    }
                }
            }

            // Notify consumers of modified database statistics.
            statistics_manager_t::Refresh(TracksToRefresh);

            // Force foobar2000 to reread the actual file metadata.
            if (TracksToReload.get_count() > 0)
            {
                fb2k::inMainThread([TracksToReload]() 
                {
                    if (!core_api::are_services_available())
                        return;

                    RefreshFileMetadata(TracksToReload);
                });
            }

            console::print(STR_COMPONENT_BASENAME " synchronization completed. Imported: ", Imported, ", initialized: ", Initialized, ", preserved: ", Preserved, ", failed: ", Failed, ".");
        }

        /// <summary>
        /// 
        /// </summary>
        static void RefreshFileMetadata(metadb_handle_list_cref hTracks)
        {
            if (hTracks.get_count() == 0)
                return;

            completion_notify_ptr Notify = new service_impl_t<metadata_reload_completion_t>(hTracks);

            metadb_io_v2::get()->load_info_async(hTracks, metadb_io::load_info_force, nullptr, metadb_io_v2::op_flag_background | metadb_io_v2::op_flag_delay_ui, Notify);
        }

        /// <summary>
        /// Returns true if the metadata cache is stale.
        /// </summary>
        /// <returns></returns>
        static bool IsMetadataCacheStale(const metadb_handle_ptr & hTrack, const file_info & fileInfo, metadb_index_hash newHash) noexcept
        {
            try
            {
                auto Client = metadb_index_client_t::Instance();

                // Get cached metadata.
                auto InfoContainer = hTrack->get_info_ref();

                if (!InfoContainer.is_valid())
                    return true;

                const auto & CachedInfo = InfoContainer->info();

                // Compare the identities.
                const auto CachedHash = Client->transform(CachedInfo, hTrack->get_location());

                if (CachedHash != newHash)
                    return true;

                // Compare the timestamps.
                const char * CachedTimestamps = CachedInfo.meta_get(TagTimestamps, 0);
                const char * FileTimestamps   = fileInfo.meta_get(TagTimestamps, 0);

                const auto CachedTimestampValue = CachedTimestamps != nullptr ? CachedTimestamps : "";
                const auto FileTimestampValue = FileTimestamps != nullptr ? FileTimestamps : "";

                if (std::strcmp(CachedTimestampValue, FileTimestampValue) != 0)
                    return true;

                // Compare the rating.
                const char * CachedRating = CachedInfo.meta_get(TagRating, 0);
                const char * FileRating   = fileInfo.meta_get(TagRating, 0);

                const auto CachedRatingValue = CachedRating != nullptr ? CachedRating : "";
                const auto FileRatingValue = FileRating != nullptr ? FileRating : "";

                if (std::strcmp(CachedRatingValue, FileRatingValue) != 0)
                    return true;

                return false;
            }
            catch (const std::exception & e)
            {
                console::print(STR_COMPONENT_BASENAME " failed to compare cached metadata: ", e.what());

                // When comparison fails, request a reload.
                return true;
            }
        }

    private:
        std::jthread _SynchronizationThread;
        std::mutex _SynchronizationMutex;
    };

    FB2K_SERVICE_FACTORY(media_library_callback_t);
}
