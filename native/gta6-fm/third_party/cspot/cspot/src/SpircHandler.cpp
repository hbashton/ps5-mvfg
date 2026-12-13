#include "SpircHandler.h"

#include <cstdint>      // for uint8_t
#include <cstdlib>      // for realloc
#include <cstring>      // for strcpy
#include <memory>       // for shared_ptr, make_unique, unique_ptr
#include <type_traits>  // for remove_extent_t
#include <utility>      // for move

#include "BellLogger.h"      // for AbstractLogger
#include "CSpotContext.h"    // for Context::ConfigState, Context (ptr only)
#include "Logger.h"          // for CSPOT_LOG
#include "MercurySession.h"  // for MercurySession, MercurySession::Response
#include "NanoPBHelper.h"    // for pbDecode
#include "Packet.h"          // for cspot
#include "PlaybackState.h"   // for PlaybackState, PlaybackState::State
#include "TrackPlayer.h"     // for TrackPlayer
#include "TrackQueue.h"
#include "TrackReference.h"     // for TrackReference
#include "Utils.h"              // for stringHexToBytes
#include "pb_decode.h"          // for pb_release
#include "protobuf/spirc.pb.h"  // for Frame, State, Frame_fields, MessageTy...

using namespace cspot;

SpircHandler::SpircHandler(std::shared_ptr<cspot::Context> ctx) {
  this->playbackState = std::make_shared<PlaybackState>(ctx);
  this->trackQueue = std::make_shared<cspot::TrackQueue>(ctx, playbackState);

  auto EOFCallback = [this]() {
    if (trackQueue->isFinished()) {
      sendEvent(EventType::DEPLETED);
    }
  };

  auto trackLoadedCallback = [this](std::shared_ptr<QueuedTrack> track,
                                    bool paused = false) {
    std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
    playbackState->setPlaybackState(paused ? PlaybackState::State::Paused
                                           : PlaybackState::State::Playing);
    playbackState->updatePositionMs(track->requestedPosition);

    this->notify();

    // Send playback start event, pause/unpause per request
    sendEvent(EventType::PLAYBACK_START, (int)track->requestedPosition);
    sendEvent(EventType::PLAY_PAUSE, paused);
  };

  this->ctx = ctx;
  this->trackPlayer = std::make_shared<TrackPlayer>(
      ctx, trackQueue, EOFCallback, trackLoadedCallback);

  // Subscribe to mercury on session ready
  ctx->session->setConnectedHandler([this]() { this->subscribeToMercury(); });
}

void SpircHandler::subscribeToMercury() {
  auto responseLambda = [this](MercurySession::Response& res) {
    if (res.fail)
      return;

    sendCmd(MessageType_kMessageTypeHello);
    CSPOT_LOG(debug, "Sent kMessageTypeHello!");

    // Assign country code
    this->ctx->config.countryCode = this->ctx->session->getCountryCode();
  };
  auto subscriptionLambda = [this](MercurySession::Response& res) {
    if (res.fail || res.parts.empty()) {
      CSPOT_LOG(error, "Ignoring empty Spotify subscription frame");
      return;
    }
    CSPOT_LOG(debug, "Received subscription response");

    this->handleFrame(res.parts[0]);
  };

  ctx->session->executeSubscription(
      MercurySession::RequestType::SUB,
      "hm://remote/user/" + ctx->config.username + "/", responseLambda,
      subscriptionLambda);
}

void SpircHandler::loadTrackFromURI(const std::string& uri) {}

bool SpircHandler::loadContext(const std::string& contextUri,
                               const std::vector<std::string>& trackUris,
                               uint32_t index, bool shuffled) {
  if (index >= trackUris.size()) {
    return false;
  }

  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);

  auto& state = playbackState->innerFrame.state;
  char* newContextUri = static_cast<char*>(
      realloc(state.context_uri, contextUri.size() + 1));
  if (newContextUri == nullptr) {
    CSPOT_LOG(error, "Failed to allocate context URI");
    return false;
  }
  state.context_uri = newContextUri;
  memcpy(state.context_uri, contextUri.c_str(), contextUri.size() + 1);

  this->trackPlayer->start();

  // The same state a Load frame leaves behind (see handleFrame).
  playbackState->remoteTracks.clear();
  for (const auto& uri : trackUris) {
    TrackReference track;
    track.uri = uri;
    track.context = contextUri;
    track.decodeURI();
    playbackState->remoteTracks.push_back(track);
  }
  state.has_playing_track_index = true;
  state.playing_track_index = index;
  state.has_shuffle = true;
  state.shuffle = shuffled;

  playbackState->setActive(true);
  playbackState->updatePositionMs(0);
  playbackState->setPlaybackState(PlaybackState::State::Playing);
  trackQueue->updateTracks(0, true);
  this->notify();

  // Stop the current track, if any
  trackPlayer->resetState();
  return true;
}

std::string SpircHandler::contextUri() {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  const char* uri = playbackState->innerFrame.state.context_uri;
  return uri ? uri : "";
}

void SpircHandler::seekMs(uint32_t position) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  // The Seek frame's steps (handleFrame), started here.
  this->trackPlayer->seekMs(position);
  playbackState->updatePositionMs(position);
  notify();
  sendEvent(EventType::SEEK, (int)position);
}

bool SpircHandler::jumpTo(uint32_t index) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  if (!trackQueue->jumpTo(index)) {
    return false;
  }
  playbackState->updatePositionMs(0);
  playbackState->setPlaybackState(PlaybackState::State::Playing);
  this->notify();
  trackPlayer->resetState();
  return true;
}

void SpircHandler::appendToContext(const std::vector<std::string>& trackUris) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  const std::string context = contextUri();
  std::vector<TrackReference> tracks;
  for (const auto& uri : trackUris) {
    TrackReference track;
    track.uri = uri;
    track.context = context;
    track.decodeURI();
    tracks.push_back(track);
  }
  trackQueue->appendTracks(tracks);
  this->notify();
}

void SpircHandler::notifyAudioEnded() {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  playbackState->updatePositionMs(0);
  notify();
  trackPlayer->resetState(true);
}

void SpircHandler::notifyAudioReachedPlayback(std::string_view identifier) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  std::shared_ptr<QueuedTrack> currentTrack;

  /* Validation and queue advancement happen as one atomic operation inside
   * TrackQueue: a Load/Replace frame can rebuild the queue from the mercury
   * thread at any moment, and a stale notification (e.g. from a stream that
   * predates the rebuild) must neither consume the pending notify nor pop the
   * queue one track early - that desyncs playback with no way to resync.
   * Callers that cannot identify the playing track (flow mode) pass an empty
   * identifier and keep the legacy behavior. */
  switch (trackQueue->notifyTrackReached(identifier, currentTrack)) {
    case TrackQueue::Reached::IGNORED:
      return;
    case TrackQueue::Reached::CONSUMED_PENDING:
      playbackState->updatePositionMs(currentTrack->requestedPosition);

      // Reset position in queued track
      currentTrack->requestedPosition = 0;
      break;
    case TrackQueue::Reached::ADVANCED:
      playbackState->updatePositionMs(0);
      break;
  }

  this->notify();

  sendEvent(EventType::TRACK_INFO, currentTrack->trackInfo);
}

void SpircHandler::updatePositionMs(uint32_t position) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  playbackState->updatePositionMs(position);
  notify();
}

void SpircHandler::disconnect() {
  this->ctx->session->disable();
  this->trackQueue->stopTask();
  this->trackPlayer->stop();
  this->ctx->session->disconnect();
}

void SpircHandler::handleFrame(std::vector<uint8_t>& data) {
  std::unique_lock<std::recursive_mutex> frameLock(playbackState->frameMutex);

  // Decode received spirc frame
  if (!playbackState->decodeRemoteFrame(data)) {
    CSPOT_LOG(error, "Ignoring malformed remote playback frame");
    return;
  }

  switch (playbackState->remoteFrame.typ) {
    case MessageType_kMessageTypeNotify: {
      CSPOT_LOG(debug, "Notify frame");

      // Pause the playback if another player took control
      if (playbackState->isActive() &&
          playbackState->remoteFrame.device_state.is_active) {
        CSPOT_LOG(debug, "Another player took control, pausing playback");
        playbackState->setActive(false);
        frameLock.unlock();
        this->trackPlayer->stop();
        sendEvent(EventType::DISC);
      }
      break;
    }
    case MessageType_kMessageTypeSeek: {
      this->trackPlayer->seekMs(playbackState->remoteFrame.position);

      playbackState->updatePositionMs(playbackState->remoteFrame.position);

      notify();

      sendEvent(EventType::SEEK, (int)playbackState->remoteFrame.position);
      break;
    }
    case MessageType_kMessageTypeVolume:
      playbackState->setVolume(playbackState->remoteFrame.volume);
      this->notify();
      sendEvent(EventType::VOLUME, (int)playbackState->remoteFrame.volume);
      break;
    case MessageType_kMessageTypePause:
      setPause(true);
      sendEvent(EventType::REMOTE_PLAY_PAUSE, true);
      break;
    case MessageType_kMessageTypePlay:
      setPause(false);
      sendEvent(EventType::REMOTE_PLAY_PAUSE, false);
      break;
    case MessageType_kMessageTypeNext:
      if (nextSong()) {
        sendEvent(EventType::NEXT);
      }
      break;
    case MessageType_kMessageTypePrev:
      if (previousSong()) {
        sendEvent(EventType::PREV);
      }
      break;
    case MessageType_kMessageTypeLoad: {
      this->trackPlayer->start();

      CSPOT_LOG(debug, "Load frame %d!", playbackState->remoteTracks.size());

      if (playbackState->remoteTracks.size() == 0) {
        CSPOT_LOG(info, "No tracks in frame, stopping playback");
        trackPlayer->resetState(true);
        playbackState->setPlaybackState(PlaybackState::State::Paused);
        this->notify();
        sendEvent(EventType::REMOTE_LOAD, 0);
        break;
      }

      playbackState->setActive(true);

      playbackState->updatePositionMs(playbackState->remoteFrame.position);
      playbackState->setPlaybackState(PlaybackState::State::Playing);

      playbackState->syncWithRemote();

      // A phone LOAD can carry a stale/global index with a one-track window.
      // That window has one unambiguous current track, so retry it at index 0.
      const size_t remoteTrackCount = playbackState->remoteTracks.size();
      bool queueAccepted = trackQueue->updateTracks(
          playbackState->remoteFrame.state.position_ms, true);
      if (!queueAccepted && remoteTrackCount == 1) {
        playbackState->innerFrame.state.playing_track_index = 0;
        queueAccepted = trackQueue->updateTracks(
            playbackState->remoteFrame.state.position_ms, true);
      }

      if (!queueAccepted) {
        CSPOT_LOG(error, "Rejected remote track queue index");
        playbackState->setPlaybackState(PlaybackState::State::Paused);
        trackPlayer->resetState(true);
        this->notify();
        sendEvent(EventType::REMOTE_LOAD, -static_cast<int>(remoteTrackCount));
        break;
      }

      this->notify();

      // Stop the current track, if any
      sendEvent(EventType::REMOTE_LOAD, static_cast<int>(remoteTrackCount));
      trackPlayer->resetState();
      break;
    }
    case MessageType_kMessageTypeReplace: {
      CSPOT_LOG(debug, "Got replace frame %d",
                playbackState->remoteTracks.size());
      playbackState->syncWithRemote();

      // 1st track is the current one, but update the position
      bool cleared = trackQueue->updateTracks(
          playbackState->remoteFrame.state.position_ms +
              ctx->timeProvider->getSyncedTimestamp() -
              playbackState->innerFrame.state.position_measured_at,
          false);

      this->notify();

      // need to re-load all if streaming track is completed
      if (cleared) {
        sendEvent(EventType::FLUSH);
        trackPlayer->resetState();
      }
      break;
    }
    case MessageType_kMessageTypeShuffle: {
      CSPOT_LOG(debug, "Got shuffle frame");
      this->notify();
      break;
    }
    case MessageType_kMessageTypeRepeat: {
      CSPOT_LOG(debug, "Got repeat frame");
      this->notify();
      break;
    }
    default:
      break;
  }
}

void SpircHandler::setRemoteVolume(int volume) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  playbackState->setVolume(volume);
  notify();
}

void SpircHandler::notify() {
  this->sendCmd(MessageType_kMessageTypeNotify);
}

bool SpircHandler::skipSong(TrackQueue::SkipDirection dir) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  bool skipped = trackQueue->skipTrack(dir);

  // Reset track state
  trackPlayer->resetState(!skipped);

  // send NEXT or PREV event only when successful
  return skipped;
}

bool SpircHandler::nextSong() {
  return skipSong(TrackQueue::SkipDirection::NEXT);
}

bool SpircHandler::previousSong() {
  return skipSong(TrackQueue::SkipDirection::PREV);
}

std::shared_ptr<TrackPlayer> SpircHandler::getTrackPlayer() {
  return this->trackPlayer;
}

void SpircHandler::sendCmd(MessageType typ) {
  // Serialize current player state
  auto encodedFrame = playbackState->encodeCurrentFrame(typ);

  auto responseLambda = [=](MercurySession::Response& res) {
  };
  auto parts = MercurySession::DataParts({encodedFrame});
  ctx->session->execute(MercurySession::RequestType::SEND,
                        "hm://remote/user/" + ctx->config.username + "/",
                        responseLambda, parts);
}
void SpircHandler::setEventHandler(EventHandler handler) {
  this->eventHandler = handler;
}

void SpircHandler::setPause(bool isPaused) {
  std::lock_guard<std::recursive_mutex> frameLock(playbackState->frameMutex);
  if (isPaused) {
    CSPOT_LOG(debug, "External pause command");
    playbackState->setPlaybackState(PlaybackState::State::Paused);
  } else {
    CSPOT_LOG(debug, "External play command");

    playbackState->setPlaybackState(PlaybackState::State::Playing);
  }
  notify();
  sendEvent(EventType::PLAY_PAUSE, isPaused);
}

void SpircHandler::sendEvent(EventType type) {
  if (!eventHandler) return;
  auto event = std::make_unique<Event>();
  event->eventType = type;
  event->data = {};
  eventHandler(std::move(event));
}

void SpircHandler::sendEvent(EventType type, EventData data) {
  if (!eventHandler) return;
  auto event = std::make_unique<Event>();
  event->eventType = type;
  event->data = data;
  eventHandler(std::move(event));
}
