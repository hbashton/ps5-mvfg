#include "TrackPlayer.h"

#include <mutex>        // for mutex, scoped_lock
#include <limits>
#include <string>       // for string
#include <type_traits>  // for remove_extent_t
#include <vector>       // for vector, vector<>::value_type

#include "BellLogger.h"        // for AbstractLogger
#include "BellUtils.h"         // for BELL_SLEEP_MS
#include "Logger.h"            // for CSPOT_LOG
#include "Packet.h"            // for cspot
#include "TrackQueue.h"        // for CDNTrackStream, CDNTrackStream::TrackInfo
#include "WrappedSemaphore.h"  // for WrappedSemaphore

#ifdef BELL_VORBIS_FLOAT
#define VORBIS_SEEK(file, position) \
  (ov_time_seek(file, (double)position / 1000))
#define VORBIS_READ(file, buffer, bufferSize, section) \
  (ov_read(file, buffer, bufferSize, 0, 2, 1, section))
#else
#define VORBIS_SEEK(file, position) (ov_time_seek(file, position))
#define VORBIS_READ(file, buffer, bufferSize, section) \
  (ov_read(file, buffer, bufferSize, section))
#endif

namespace cspot {
struct Context;
struct TrackReference;
}  // namespace cspot

using namespace cspot;

static size_t vorbisReadCb(void* ptr, size_t size, size_t nmemb,
                           TrackPlayer* self) {
  try {
    return self->_vorbisRead(ptr, size, nmemb);
  } catch (...) {
    return 0;
  }
}

static int vorbisCloseCb(TrackPlayer* self) {
  try {
    return self->_vorbisClose();
  } catch (...) {
    return -1;
  }
}

static int vorbisSeekCb(TrackPlayer* self, int64_t offset, int whence) {
  try {
    return self->_vorbisSeek(offset, whence);
  } catch (...) {
    return -1;
  }
}

static long vorbisTellCb(TrackPlayer* self) {
  try {
    return self->_vorbisTell();
  } catch (...) {
    return -1;
  }
}

TrackPlayer::TrackPlayer(std::shared_ptr<cspot::Context> ctx,
                         std::shared_ptr<cspot::TrackQueue> trackQueue,
                         EOFCallback eof, TrackLoadedCallback trackLoaded)
    : bell::Task("cspot_player", 48 * 1024, 5, 1) {
  this->ctx = ctx;
  this->eofCallback = eof;
  this->trackLoaded = trackLoaded;
  this->trackQueue = trackQueue;
  this->playbackSemaphore = std::make_unique<bell::WrappedSemaphore>(5);

  // Initialize vorbis callbacks
  vorbisFile = {};
  vorbisCallbacks = {
      (decltype(ov_callbacks::read_func))&vorbisReadCb,
      (decltype(ov_callbacks::seek_func))&vorbisSeekCb,
      (decltype(ov_callbacks::close_func))&vorbisCloseCb,
      (decltype(ov_callbacks::tell_func))&vorbisTellCb,
  };
}

TrackPlayer::~TrackPlayer() {
  stop();
}

void TrackPlayer::start() {
  bool expected = false;
  if (!isRunning.compare_exchange_strong(expected, true,
                                         std::memory_order_acq_rel))
    return;
  if (!startTask()) isRunning.store(false, std::memory_order_release);
}

void TrackPlayer::stop() {
  isRunning.store(false, std::memory_order_release);
  resetState();
  {
    std::scoped_lock lock(runningMutex);
  }
  waitTask();
}

void TrackPlayer::onTaskFailure() noexcept {
  isRunning.store(false, std::memory_order_release);
  currentSongPlaying.store(false, std::memory_order_release);
  if (playbackSemaphore) playbackSemaphore->give();
}

void TrackPlayer::resetState(bool paused) {
  // Mark for reset
  this->pendingReset = true;
  this->currentSongPlaying = false;
  this->startPaused = paused;

  std::scoped_lock lock(dataOutMutex);

  CSPOT_LOG(info, "Resetting state");
}

void TrackPlayer::seekMs(size_t ms) {
  if (inFuture) {
    // We're in the middle of the next track, so we need to reset the player in order to seek
    resetState();
  }

  CSPOT_LOG(info, "Seeking...");
  this->pendingSeekPositionMs = ms;
}

void TrackPlayer::runTask() {
  std::scoped_lock lock(runningMutex);

  std::shared_ptr<QueuedTrack> track, newTrack = nullptr;

  int trackOffset = 0;
  bool eof = false;
  bool endOfQueueReached = false;

  while (isRunning) {
    // Ensure we even have any tracks to play
    if (!this->trackQueue->hasTracks() ||
        (!pendingReset && endOfQueueReached && trackQueue->isFinished())) {
      this->trackQueue->playableSemaphore->twait(300);
      continue;
    }

    // Last track was interrupted, reset to default
    if (pendingReset.exchange(false, std::memory_order_acq_rel)) {
      track = nullptr;
      inFuture = false;
    }

    endOfQueueReached = false;

    // Wait 800ms. If next reset is requested in meantime, restart the queue.
    // Gets rid of excess actions during rapid queueing
    BELL_SLEEP_MS(50);

    if (pendingReset) {
      continue;
    }

    newTrack = trackQueue->consumeTrack(track, trackOffset);

    if (newTrack == nullptr) {
      if (trackOffset == -1) {
        // Reset required
        track = nullptr;
      }

      BELL_SLEEP_MS(100);
      continue;
    }

    track = newTrack;

    inFuture = trackOffset > 0;

    if (track->state != QueuedTrack::State::READY) {
      track->loadedSemaphore->twait(5000);

      if (track->state != QueuedTrack::State::READY) {
        CSPOT_LOG(error, "Track failed to load, skipping it");
        track->abandonned = true;
        this->eofCallback();
        continue;
      }
    }

    CSPOT_LOG(info, "Got track ID=%s", track->identifier.c_str());

    currentSongPlaying = true;

    {
      std::scoped_lock lock(playbackMutex);
      try {
        currentTrackStream = track->getAudioFile();
        if (!currentTrackStream) {
          CSPOT_LOG(error, "Track became unavailable before stream open");
          track->abandonned = true;
          track->loading = false;
          currentSongPlaying = false;
          continue;
        }
        currentTrackStream->openStream();
      } catch (const std::exception& e) {
        CSPOT_LOG(error, "Failed to open audio stream: %s", e.what());
        track->abandonned = true;
        track->loading = false;
        currentTrackStream.reset();
        currentSongPlaying = false;
        continue;
      }
     
      if (pendingReset || !currentSongPlaying) {
        currentTrackStream.reset();
        continue;
      }

      if (trackOffset == 0 && pendingSeekPositionMs == 0) {
        const bool paused = startPaused.exchange(false, std::memory_order_acq_rel);
        this->trackLoaded(track, paused);
      }

      int32_t r =
          ov_open_callbacks(this, &vorbisFile, NULL, 0, vorbisCallbacks);

      if (r < 0) {
        CSPOT_LOG(error, "Could not open Spotify Ogg stream (%d)", r);
        track->abandonned = true;
        track->loading = false;
        currentTrackStream.reset();
        currentSongPlaying = false;
        eof = true;
      } else {
        if (pendingSeekPositionMs > 0) {
          track->requestedPosition = pendingSeekPositionMs;
        }

        if (track->requestedPosition > 0) {
          VORBIS_SEEK(&vorbisFile, track->requestedPosition);
        }

        eof = false;
        track->loading = true;

        CSPOT_LOG(info, "Playing");

        while (!eof && currentSongPlaying) {
          // Execute seek if needed
          const size_t pendingSeek =
              pendingSeekPositionMs.exchange(0, std::memory_order_acq_rel);
          if (pendingSeek > 0) {
            const uint32_t seekPosition = static_cast<uint32_t>(pendingSeek);
            // Seek to the new position
            VORBIS_SEEK(&vorbisFile, seekPosition);
          }

          long ret = VORBIS_READ(&vorbisFile, (char*)&pcmBuffer[0],
                                 pcmBuffer.size(), &currentSection);

          if (ret == 0) {
            CSPOT_LOG(info, "EOF");
            // and done :)
            eof = true;
          } else if (ret < 0) {
            CSPOT_LOG(error, "An error has occured in the stream %d", ret);
            track->abandonned = true;
            currentSongPlaying = false;
            eof = true;
          } else {
            if (this->dataCallback != nullptr) {
              std::size_t toWrite = static_cast<std::size_t>(ret);

              while (!eof && currentSongPlaying && !pendingReset && toWrite > 0) {
                std::size_t written = 0;
                {
                  std::scoped_lock dataOutLock(dataOutMutex);
                  // If reset happened during playback, return
                  if (!currentSongPlaying || pendingReset)
                    break;

                  written = dataCallback(
                      pcmBuffer.data() + (static_cast<size_t>(ret) - toWrite),
                      toWrite, track->identifier);
                }
                if (written == 0) BELL_SLEEP_MS(50);
                if (written > toWrite) {
                  CSPOT_LOG(error,
                            "Audio callback returned an invalid byte count");
                  currentSongPlaying = false;
                  break;
                }
                toWrite -= written;
              }
            }
          }
        }
        ov_clear(&vorbisFile);

        CSPOT_LOG(info, "Playing done");

        // always move back to LOADING (ensure proper seeking after last track has been loaded)
        currentTrackStream = nullptr;
        track->loading = false;
      }
    }

    if (eof) {
      if (trackQueue->isFinished()) {
        endOfQueueReached = true;
      }

      this->eofCallback();
    }
  }
}

size_t TrackPlayer::_vorbisRead(void* ptr, size_t size, size_t nmemb) {
  if (this->currentTrackStream == nullptr) {
    return 0;
  }
  if (size != 0 && nmemb > std::numeric_limits<size_t>::max() / size)
    return 0;
  return this->currentTrackStream->readBytes((uint8_t*)ptr, nmemb * size);
}

size_t TrackPlayer::_vorbisClose() {
  return 0;
}

int TrackPlayer::_vorbisSeek(int64_t offset, int whence) {
  if (this->currentTrackStream == nullptr) {
    return 0;
  }
  switch (whence) {
    case 0:
      this->currentTrackStream->seek(offset);  // Spotify header offset
      break;
    case 1:
      this->currentTrackStream->seek(this->currentTrackStream->getPosition() +
                                     offset);
      break;
    case 2:
      this->currentTrackStream->seek(this->currentTrackStream->getSize() +
                                     offset);
      break;
  }

  return 0;
}

long TrackPlayer::_vorbisTell() {
  if (this->currentTrackStream == nullptr) {
    return 0;
  }
  return this->currentTrackStream->getPosition();
}

void TrackPlayer::setDataCallback(DataCallback callback) {
  this->dataCallback = callback;
}
