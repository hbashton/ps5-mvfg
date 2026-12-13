#include "TrackQueue.h"
#include <pb_decode.h>
#include "spotify_core.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>

#include "AccessKeyFetcher.h"
#include "BellTask.h"
#include "CDNAudioFile.h"
#include "CSpotContext.h"
#include "HTTPClient.h"
#include "Logger.h"
#include "Utils.h"
#include "WrappedSemaphore.h"
#ifdef BELL_ONLY_CJSON
#include "cJSON.h"
#else
#include "nlohmann/json.hpp"      // for basic_json<>::object_t, basic_json
#include "nlohmann/json_fwd.hpp"  // for json
#endif
#include "protobuf/metadata.pb.h"

using namespace cspot;
namespace TrackDataUtils {
bool countryListContains(char* countryList, const char* country) {
  if (!countryList || !country) return false;
  const size_t countryLength = strlen(country);
  if (countryLength < 2) return false;
  const size_t countryList_length = strlen(countryList);
  for (int x = 0; x + 1 < countryList_length; x += 2) {
    if (countryList[x] == country[0] && countryList[x + 1] == country[1]) {
      return true;
    }
  }
  return false;
}

bool doRestrictionsApply(Restriction* restrictions, int count,
                         const char* country) {
  for (int x = 0; x < count; x++) {
    if (restrictions[x].countries_allowed != nullptr) {
      return !countryListContains(restrictions[x].countries_allowed, country);
    }

    if (restrictions[x].countries_forbidden != nullptr) {
      return countryListContains(restrictions[x].countries_forbidden, country);
    }
  }

  return false;
}

bool canPlayTrack(Track& trackInfo, int altIndex, const char* country) {
  if (altIndex < 0) {

  } else {
    for (int x = 0; x < trackInfo.alternative[altIndex].restriction_count;
         x++) {
      if (trackInfo.alternative[altIndex].restriction[x].countries_allowed !=
          nullptr) {
        return countryListContains(
            trackInfo.alternative[altIndex].restriction[x].countries_allowed,
            country);
      }

      if (trackInfo.alternative[altIndex].restriction[x].countries_forbidden !=
          nullptr) {
        return !countryListContains(
            trackInfo.alternative[altIndex].restriction[x].countries_forbidden,
            country);
      }
    }
  }
  return true;
}
}  // namespace TrackDataUtils

// The cover to show: LARGE (640 px) suits most screens; then XLARGE, then
// whatever comes first. Images without a size field count as DEFAULT.
static const Image& pickImage(const Image* images, pb_size_t count) {
  for (ImageSize wanted : {ImageSize_IMAGE_LARGE, ImageSize_IMAGE_XLARGE}) {
    for (pb_size_t i = 0; i < count; i++) {
      if (images[i].has_size && images[i].size == wanted)
        return images[i];
    }
  }
  return images[0];
}

void TrackInfo::loadPbTrack(Track* pbTrack, const std::vector<uint8_t>& gid) {
  // Generate ID based on GID
  trackId = bytesToHexString(gid);

  name = std::string(pbTrack->name);

  if (pbTrack->artist_count > 0) {
    // Handle artist data
    artist = std::string(pbTrack->artist[0].name);
  }

  if (pbTrack->has_album) {
    // Handle album data
    album = std::string(pbTrack->album.name);

    if (pbTrack->album.has_cover_group &&
        pbTrack->album.cover_group.image_count > 0) {
      auto imageId = pbArrayToVector(
          pickImage(pbTrack->album.cover_group.image,
                    pbTrack->album.cover_group.image_count)
              .file_id);
      imageUrl = "https://i.scdn.co/image/" + bytesToHexString(imageId);
    }
  }

  number = pbTrack->has_number ? pbTrack->number : 0;
  discNumber = pbTrack->has_disc_number ? pbTrack->disc_number : 0;
  duration = pbTrack->duration;
}

void TrackInfo::loadPbEpisode(Episode* pbEpisode,
                              const std::vector<uint8_t>& gid) {
  // Generate ID based on GID
  trackId = bytesToHexString(gid);

  name = std::string(pbEpisode->name);

  if (pbEpisode->covers != nullptr && pbEpisode->covers->image_count > 0) {
    // Handle episode info
    auto imageId = pbArrayToVector(pbEpisode->covers->image[0].file_id);
    imageUrl = "https://i.scdn.co/image/" + bytesToHexString(imageId);
  }

  number = pbEpisode->has_number ? pbEpisode->number : 0;
  discNumber = 0;
  duration = pbEpisode->duration;
}

QueuedTrack::QueuedTrack(TrackReference& ref,
                         std::shared_ptr<cspot::Context> ctx,
                         uint32_t requestedPosition)
    : ctx(ctx) {
  this->requestedPosition.store(requestedPosition, std::memory_order_relaxed);
  // A file id alone cannot prove which playback instance a notification is
  // about (same track queued twice, PREV restart), so every queue entry gets
  // a process-unique sequence number woven into its identifier
  static std::atomic<uint32_t> seq(0);
  instanceSeq = ++seq;

  this->ref = ref;

  loadedSemaphore = std::make_shared<bell::WrappedSemaphore>();
  state = State::QUEUED;
}

QueuedTrack::~QueuedTrack() {
  state = State::FAILED;
  loadedSemaphore->give();

  if (pendingMercuryRequest != 0) {
    ctx->session->unregister(pendingMercuryRequest);
  }

  if (pendingAudioKeyRequest != 0) {
    ctx->session->unregisterAudioKey(pendingAudioKeyRequest);
  }
}

std::shared_ptr<cspot::CDNAudioFile> QueuedTrack::getAudioFile() {
  if (state.load(std::memory_order_acquire) != State::READY) {
    return nullptr;
  }

  return std::make_shared<cspot::CDNAudioFile>(cdnUrl, audioKey);
}

void QueuedTrack::stepParseMetadata(Track* pbTrack, Episode* pbEpisode) {
  int alternativeCount, filesCount = 0;
  bool canPlay = false;
  AudioFile* selectedFiles = nullptr;

  const std::string countryCodeValue = ctx->session->getCountryCode();
  const char* countryCode = countryCodeValue.c_str();

  if (ref.type == TrackReference::Type::TRACK) {
    CSPOT_LOG(info, "Track name: %s", pbTrack->name);
    CSPOT_LOG(info, "Track duration: %d", pbTrack->duration);

    CSPOT_LOG(debug, "trackInfo.restriction.size() = %d",
              pbTrack->restriction_count);

    // Check if we can play the track, if not, try alternatives
    if (TrackDataUtils::doRestrictionsApply(
            pbTrack->restriction, pbTrack->restriction_count, countryCode)) {
      // Go through alternatives
      for (int x = 0; x < pbTrack->alternative_count; x++) {
        if (!TrackDataUtils::doRestrictionsApply(
                pbTrack->alternative[x].restriction,
                pbTrack->alternative[x].restriction_count, countryCode)) {
          selectedFiles = pbTrack->alternative[x].file;
          filesCount = pbTrack->alternative[x].file_count;
          trackId = pbArrayToVector(pbTrack->alternative[x].gid);
          break;
        }
      }
    } else {
      // We can play the track
      selectedFiles = pbTrack->file;
      filesCount = pbTrack->file_count;
      trackId = pbArrayToVector(pbTrack->gid);
    }

    if (trackId.size() > 0) {
      // Load track information
      trackInfo.loadPbTrack(pbTrack, trackId);
    }
  } else {
    // Handle episodes
    CSPOT_LOG(info, "Episode name: %s", pbEpisode->name);
    CSPOT_LOG(info, "Episode duration: %d", pbEpisode->duration);

    CSPOT_LOG(debug, "episodeInfo.restriction.size() = %d",
              pbEpisode->restriction_count);

    // Check if we can play the episode
    if (!TrackDataUtils::doRestrictionsApply(pbEpisode->restriction,
                                             pbEpisode->restriction_count,
                                             countryCode)) {
      selectedFiles = pbEpisode->file;
      filesCount = pbEpisode->file_count;
      trackId = pbArrayToVector(pbEpisode->gid);

      // Load track information
      trackInfo.loadPbEpisode(pbEpisode, trackId);
    }
  }

  // Find playable file
  for (int x = 0; x < filesCount; x++) {
    CSPOT_LOG(debug, "File format: %d", selectedFiles[x].format);
    if (gta6fm::spotify::is_premium_audio_candidate(
            static_cast<uint32_t>(selectedFiles[x].format),
            static_cast<uint32_t>(ctx->config.audioFormat))) {
      fileId = pbArrayToVector(selectedFiles[x].file_id);
      break;  // If file found stop searching
    }

  }

  // No viable files found for playback
  if (fileId.size() == 0) {
    CSPOT_LOG(info, "File not available for playback");

    // no alternatives for song
    state = State::FAILED;
    loadedSemaphore->give();
    return;
  }

  // Assign track identifier, unique per queue entry, not just per file
  identifier = bytesToHexString(fileId) + "#" + std::to_string(instanceSeq);

  state = State::KEY_REQUIRED;
}

void QueuedTrack::stepLoadAudioFile(
    std::mutex& trackListMutex,
    std::shared_ptr<bell::WrappedSemaphore> updateSemaphore) {
  // Request audio key
  state = State::PENDING_KEY;
  this->pendingAudioKeyRequest = ctx->session->requestAudioKey(
      trackId, fileId,
      [weakTrack = weak_from_this(), &trackListMutex, updateSemaphore](
          bool success, const std::vector<uint8_t>& audioKey) {
        auto self = weakTrack.lock();
        if (!self) return;
        std::scoped_lock lock(trackListMutex);

        if (success && audioKey.size() >= sizeof(uint32_t)) {
          CSPOT_LOG(info, "Got audio key");
          self->audioKey =
              std::vector<uint8_t>(audioKey.begin() + 4, audioKey.end());

          self->state = State::CDN_REQUIRED;
        } else {
          CSPOT_LOG(error, "Failed to get audio key");
          self->state = State::FAILED;
          self->loadedSemaphore->give();
        }
        updateSemaphore->give();
      });
  if (pendingAudioKeyRequest == 0) {
    state = State::FAILED;
    loadedSemaphore->give();
  }
}

void QueuedTrack::stepLoadCDNUrl(const std::string& accessKey) {
  if (accessKey.size() == 0) {
    // Wait for access key
    return;
  }

  // Request CDN URL
  CSPOT_LOG(info, "Received access key, fetching CDN URL...");

  try {

    std::string requestUrl = string_format(
        "https://api.spotify.com/v1/storage-resolve/files/audio/interactive/"
        "%s?alt=json&product=9",
        bytesToHexString(fileId).c_str());

    auto req = bell::HTTPClient::get(
        requestUrl, {bell::HTTPClient::ValueHeader(
                        {"Authorization", "Bearer " + accessKey})});
    if (!req) throw std::runtime_error("Spotify CDN request failed");

    // Wait for response
    std::string_view result = req->body();

#ifdef BELL_ONLY_CJSON
    auto cjsonDeleter = [](cJSON* value) { cJSON_Delete(value); };
    std::unique_ptr<cJSON, decltype(cjsonDeleter)> jsonResult(
        cJSON_ParseWithLength(result.data(), result.size()), cjsonDeleter);
    cJSON* cdnUrls = jsonResult ? cJSON_GetObjectItemCaseSensitive(jsonResult.get(), "cdnurl") : nullptr;
    cJSON* firstUrl = cJSON_IsArray(cdnUrls) ? cJSON_GetArrayItem(cdnUrls, 0) : nullptr;
    if (!cJSON_IsString(firstUrl) || firstUrl->valuestring == nullptr) {
      throw std::runtime_error("Invalid Spotify CDN URL response");
    }
    cdnUrl = firstUrl->valuestring;
#else
    auto jsonResult = nlohmann::json::parse(result);
    if (!jsonResult.is_object() || !jsonResult.contains("cdnurl") ||
        !jsonResult["cdnurl"].is_array() || jsonResult["cdnurl"].empty() ||
        !jsonResult["cdnurl"][0].is_string())
      throw std::runtime_error("Invalid Spotify CDN URL response");
    cdnUrl = jsonResult["cdnurl"][0].get<std::string>();
#endif
    if (cdnUrl.empty() || cdnUrl.size() > 4096)
      throw std::runtime_error("Invalid Spotify CDN URL length");

    CSPOT_LOG(info, "Spotify CDN URL resolved");
    state = State::READY;
    loadedSemaphore->give();
  } catch (...) {
    CSPOT_LOG(error, "Cannot fetch CDN URL");
    state = State::FAILED;
    loadedSemaphore->give();
  }
}

void QueuedTrack::expire() {
  if (state != State::QUEUED) {
    state = State::FAILED;
    loadedSemaphore->give();
  }
}

void QueuedTrack::stepLoadMetadata(
    Track* pbTrack, Episode* pbEpisode, std::mutex& trackListMutex,
    std::shared_ptr<bell::WrappedSemaphore> updateSemaphore) {

  // Prepare request ID
  std::string requestUrl = string_format(
      "hm://metadata/3/%s/%s",
      ref.type == TrackReference::Type::TRACK ? "track" : "episode",
      bytesToHexString(ref.gid).c_str());

  auto responseHandler = [weakTrack = weak_from_this(), pbTrack, pbEpisode,
                          &trackListMutex, updateSemaphore](
                             MercurySession::Response& res) {
    auto self = weakTrack.lock();
    if (!self) return;
    std::scoped_lock lock(trackListMutex);

    if (res.fail || res.parts.empty()) {
      // Invalid metadata, cannot proceed
      self->state = State::FAILED;
      updateSemaphore->give();
      self->loadedSemaphore->give();
      return;
    }

    // Parse the metadata
    bool decoded = false;
    if (self->ref.type == TrackReference::Type::TRACK) {
      pb_release(Track_fields, pbTrack);
      decoded = pbDecode(*pbTrack, Track_fields, res.parts[0]);
    } else {
      pb_release(Episode_fields, pbEpisode);
      decoded = pbDecode(*pbEpisode, Episode_fields, res.parts[0]);
    }
    if (!decoded) {
      if (self->ref.type == TrackReference::Type::TRACK)
        pb_release(Track_fields, pbTrack);
      else
        pb_release(Episode_fields, pbEpisode);
      self->state = State::FAILED;
      self->loadedSemaphore->give();
      updateSemaphore->give();
      return;
    }

    // Parse received metadata
    self->stepParseMetadata(pbTrack, pbEpisode);

    updateSemaphore->give();
  };
  // Publish pending state before a fast response can run its callback.
  state = State::PENDING_META;
  // Execute the request
  pendingMercuryRequest = ctx->session->execute(
      MercurySession::RequestType::GET, requestUrl, responseHandler);
  if (pendingMercuryRequest == 0) {
    state = State::FAILED;
    loadedSemaphore->give();
  }
}

TrackQueue::TrackQueue(std::shared_ptr<cspot::Context> ctx,
                       std::shared_ptr<cspot::PlaybackState> state)
    : bell::Task("CSpotTrackQueue", 1024 * 32, 2, 1),
      playbackState(state),
      ctx(ctx) {
  accessKeyFetcher = std::make_shared<cspot::AccessKeyFetcher>(ctx);
  processSemaphore = std::make_shared<bell::WrappedSemaphore>();
  playableSemaphore = std::make_shared<bell::WrappedSemaphore>();

  // Assign encode callback to track list; the encoder runs on whatever
  // thread sends a frame, so hand it the list together with its guard
  pbTracksArg = {&tracksMutex, &currentTracks};
  playbackState->innerFrame.state.track.funcs.encode =
      &TrackReference::pbEncodeTrackList;
  playbackState->innerFrame.state.track.arg = &pbTracksArg;
  pbTrack = Track_init_zero;
  pbEpisode = Episode_init_zero;

  // Start the task
  isRunning = true;
  if (!startTask()) isRunning = false;
};

TrackQueue::~TrackQueue() {
  stopTask();

  std::scoped_lock lock(tracksMutex);

  pb_release(Track_fields, &pbTrack);
  pb_release(Episode_fields, &pbEpisode);
}

TrackInfo TrackQueue::getTrackInfo(std::string_view identifier) {
  // preloadedTracks can be rebuilt by the mercury thread at any moment
  std::scoped_lock lock(tracksMutex);

  for (auto& track : preloadedTracks) {
    if (track->identifier == identifier)
      return track->trackInfo;
  }
  return TrackInfo{};
}

void TrackQueue::runTask() {
  std::scoped_lock lock(runningMutex);

  std::deque<std::shared_ptr<QueuedTrack>> trackQueue;

  while (isRunning) {
    processSemaphore->twait(100);

    {
      // currentTracksIndex and preloadedTracks are mutated by other threads
      // under tracksMutex, read them under it as well
      std::scoped_lock lock(tracksMutex);

      // Do not request a Login5 token while the Connect device is idle. Apart
      // from wasting a network request, repeated failed requests can trigger
      // Spotify's rate limit before a phone has actually queued playback.
      if (currentTracksIndex < 0 ||
          static_cast<size_t>(currentTracksIndex) >= currentTracks.size() ||
          preloadedTracks.empty()) {
        continue;
      }

      trackQueue = preloadedTracks;
    }

    // Make sure we have the newest access key only when there are queued
    // tracks that need metadata/CDN resolution.
    accessKey = accessKeyFetcher->getAccessKey();

    for (auto& track : trackQueue) {
      if (track) {
        this->processTrack(track);
      }
    }
  }
}

void TrackQueue::stopTask() {
  isRunning.store(false, std::memory_order_release);
  processSemaphore->give();
  {
    std::scoped_lock lock(runningMutex);
  }
  waitTask();
}

void TrackQueue::onTaskFailure() noexcept {
  isRunning.store(false, std::memory_order_release);
  if (processSemaphore) processSemaphore->give();
  if (playableSemaphore) playableSemaphore->give();
}

std::shared_ptr<QueuedTrack> TrackQueue::consumeTrack(
    std::shared_ptr<QueuedTrack> prevTrack, int& offset) {
  std::scoped_lock lock(tracksMutex);

  if (currentTracksIndex == -1 || currentTracksIndex >= currentTracks.size() ||
      preloadedTracks.empty()) {
    return nullptr;
  }

  // No previous track, return head
  if (prevTrack == nullptr) {
    offset = 0;

    return preloadedTracks[0];
  }

  // if (currentTracksIndex + preloadedTracks.size() >= currentTracks.size()) {
  //   offset = -1;

  //   // Last track in queue
  //   return nullptr;
  // }

  auto prevTrackIter =
      std::find(preloadedTracks.begin(), preloadedTracks.end(), prevTrack);

  if (prevTrackIter != preloadedTracks.end()) {
    // Get offset of next track
    offset = prevTrackIter - preloadedTracks.begin() + 1;
  } else {
    offset = 0;
  }

  if (offset >= preloadedTracks.size()) {
    // Last track in preloaded queue
    return nullptr;
  }

  // Return the current track
  return preloadedTracks[offset];
}

void TrackQueue::processTrack(std::shared_ptr<QueuedTrack> track) {
  switch (track->state) {
    case QueuedTrack::State::QUEUED:
      track->stepLoadMetadata(&pbTrack, &pbEpisode, tracksMutex,
                              processSemaphore);
      break;
    case QueuedTrack::State::KEY_REQUIRED:
      track->stepLoadAudioFile(tracksMutex, processSemaphore);
      break;
    case QueuedTrack::State::CDN_REQUIRED:
      track->stepLoadCDNUrl(accessKey);

      if (track->state == QueuedTrack::State::READY) {
        // queueNextTrack() mutates preloadedTracks, which other threads
        // access under tracksMutex; this runs on the queue task
        std::scoped_lock lock(tracksMutex);
        if (preloadedTracks.size() < MAX_TRACKS_PRELOAD) {
          // Queue a new track to preload
          queueNextTrack(preloadedTracks.size());
        }
      }
      break;
    default:
      // Do not perform any action
      break;
  }
}

bool TrackQueue::queueNextTrack(int offset, uint32_t positionMs) {
  const int requestedRefIndex = offset + currentTracksIndex;

  if (requestedRefIndex < 0 || requestedRefIndex >= currentTracks.size()) {
    return false;
  }

  // in case we re-queue current track, make sure position is updated (0)
  if (offset == 0 && preloadedTracks.size() &&
      preloadedTracks[0]->ref == currentTracks[currentTracksIndex]) {
    preloadedTracks.pop_front();
  }

  if (offset <= 0) {
    preloadedTracks.push_front(std::make_shared<QueuedTrack>(
        currentTracks[requestedRefIndex], ctx, positionMs));
  } else {
    preloadedTracks.push_back(std::make_shared<QueuedTrack>(
        currentTracks[requestedRefIndex], ctx, positionMs));
  }

  return true;
}

bool TrackQueue::skipTrack(SkipDirection dir, bool expectNotify) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  std::scoped_lock lock(tracksMutex);

  return skipTrackUnlocked(dir, expectNotify);
}

bool TrackQueue::skipTrackUnlocked(SkipDirection dir, bool expectNotify) {
  bool skipped = true;

  if (dir == SkipDirection::PREV) {
    const auto now = ctx->timeProvider->getSyncedTimestamp();
    const uint64_t elapsed = now >= playbackState->innerFrame.state.position_measured_at
                                 ? now - playbackState->innerFrame.state.position_measured_at
                                 : 0;
    const uint64_t position =
        !playbackState->innerFrame.state.has_position_ms
            ? 0
            : static_cast<uint64_t>(playbackState->innerFrame.state.position_ms) +
                  elapsed;

    if (currentTracksIndex > 0 && position < 3000) {
      queueNextTrack(-1);

      if (preloadedTracks.size() > MAX_TRACKS_PRELOAD) {
        preloadedTracks.pop_back();
      }

      currentTracksIndex--;
    } else {
      queueNextTrack(0);
    }
  } else {
    if (currentTracks.size() > currentTracksIndex + 1) {
      preloadedTracks.pop_front();

      if (!queueNextTrack(preloadedTracks.size() + 1)) {
        CSPOT_LOG(info, "Failed to queue next track");
      }

      currentTracksIndex++;
    } else {
      skipped = false;
    }
  }

  if (skipped) {
    // Update frame data
    playbackState->innerFrame.state.playing_track_index = currentTracksIndex;

    if (expectNotify) {
      // Reset position to zero
      notifyPending = true;
    }
  }

  return skipped;
}

TrackQueue::Reached TrackQueue::notifyTrackReached(
    std::string_view identifier, std::shared_ptr<QueuedTrack>& current) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  std::scoped_lock lock(tracksMutex);

  if (currentTracksIndex == -1 || currentTracksIndex >= currentTracks.size() ||
      preloadedTracks.empty()) {
    return Reached::IGNORED;
  }

  // Validate the entire path before changing the queue. A decoder can skip
  // entries without advancing the track that is currently audible.
  size_t advances = notifyPending ? 0 : 1;

  if (!identifier.empty()) {
    // Start at the expected entry. Only abandoned entries may be bypassed.
    while (advances < preloadedTracks.size() &&
           preloadedTracks[advances]->identifier != identifier &&
           preloadedTracks[advances]->abandonned) {
      ++advances;
    }

    if (advances >= preloadedTracks.size() ||
        advances >= currentTracks.size() - currentTracksIndex ||
        preloadedTracks[advances]->identifier != identifier) {
      CSPOT_LOG(info, "unexpected notification for %s while at %s => ignored",
                std::string(identifier).c_str(),
                preloadedTracks[0]->identifier.c_str());
      return Reached::IGNORED;
    }
  }

  for (size_t i = 0; i < advances; ++i) {
    skipTrackUnlocked(SkipDirection::NEXT, false);
  }

  // With an empty identifier, preserve the legacy end-of-queue behavior.
  if (preloadedTracks.empty()) {
    return Reached::IGNORED;
  }

  current = preloadedTracks[0];
  if (notifyPending) {
    notifyPending = false;
    return Reached::CONSUMED_PENDING;
  }
  return Reached::ADVANCED;
}

void TrackQueue::appendTracks(const std::vector<TrackReference>& tracks) {
  std::scoped_lock lock(tracksMutex);
  currentTracks.insert(currentTracks.end(), tracks.begin(), tracks.end());
}

size_t TrackQueue::tracksRemaining() {
  std::scoped_lock lock(tracksMutex);
  if (currentTracksIndex < 0 || currentTracksIndex >= currentTracks.size()) {
    return 0;
  }
  return currentTracks.size() - currentTracksIndex - 1;
}

bool TrackQueue::jumpTo(size_t index) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  std::scoped_lock lock(tracksMutex);
  if (index >= currentTracks.size()) {
    return false;
  }
  // As updateTracks(initial = true), for a list we already have.
  currentTracksIndex = index;
  playbackState->innerFrame.state.playing_track_index = index;
  preloadedTracks.clear();
  queueNextTrack(0, 0);
  notifyPending = true;
  playableSemaphore->give();
  return true;
}

std::vector<TrackReference> TrackQueue::snapshot(int& index) {
  std::scoped_lock lock(tracksMutex);
  index = currentTracksIndex;
  return currentTracks;
}

bool TrackQueue::hasTracks() {
  std::scoped_lock lock(tracksMutex);

  return currentTracks.size() > 0;
}

bool TrackQueue::isFinished() {
  std::scoped_lock lock(tracksMutex);
  return currentTracks.empty() || currentTracksIndex < 0 ||
         static_cast<size_t>(currentTracksIndex) >= currentTracks.size() - 1;
}

bool TrackQueue::updateTracks(uint32_t requestedPosition, bool initial) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  std::scoped_lock lock(tracksMutex);
  bool cleared = true;

  // Copy requested track list
  currentTracks = playbackState->remoteTracks;
  const uint32_t requestedIndex =
      playbackState->innerFrame.state.playing_track_index;
  if (!gta6fm::spotify::connect_queue_index_valid(currentTracks.size(),
                                                  requestedIndex)) {
    currentTracks.clear();
    currentTracksIndex = -1;
    preloadedTracks.clear();
    notifyPending = false;
    return false;
  }
  currentTracksIndex = static_cast<int16_t>(requestedIndex);

  if (initial) {
    // Clear preloaded tracks
    preloadedTracks.clear();

    if (currentTracksIndex < currentTracks.size()) {
      // Push a song on the preloaded queue
      queueNextTrack(0, requestedPosition);
    }

    // We already updated track meta, mark it
    notifyPending = true;

    playableSemaphore->give();
  } else if (!preloadedTracks.empty() && preloadedTracks[0]->loading) {
    // try to not re-load track if we are still loading it

    // remove everything except first track
    preloadedTracks.erase(preloadedTracks.begin() + 1, preloadedTracks.end());

    // Push a song on the preloaded queue
    CSPOT_LOG(info, "Keeping current track %d", currentTracksIndex);
    queueNextTrack(1);

    cleared = false;
  } else {
    // Clear preloaded tracks
    preloadedTracks.clear();

    // Push a song on the preloaded queue
    CSPOT_LOG(info, "Re-loading current track");
    queueNextTrack(0, requestedPosition);
  }

  return cleared;
}
