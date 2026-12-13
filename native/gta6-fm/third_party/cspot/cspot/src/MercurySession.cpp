#include "MercurySession.h"

#include <string.h>     // for memcpy
#include <memory>       // for shared_ptr
#include <limits>
#include <mutex>        // for scoped_lock
#include <stdexcept>    // for runtime_error
#include <type_traits>  // for remove_extent_t, __underlying_type_impl<>:...
#include <utility>      // for pair
#ifndef _WIN32
#include <arpa/inet.h>  // for htons, ntohs, htonl, ntohl
#endif
#include "BellLogger.h"         // for AbstractLogger
#include "BellTask.h"           // for Task
#include "BellUtils.h"          // for BELL_SLEEP_MS
#include "Logger.h"             // for CSPOT_LOG
#include "NanoPBHelper.h"       // for pbPutString, pbDecode, pbEncode
#include "PlainConnection.h"    // for PlainConnection
#include "ShannonConnection.h"  // for ShannonConnection
#include "TimeProvider.h"       // for TimeProvider
#include "Utils.h"              // for extract, pack, hton64

using namespace cspot;

namespace {
struct MercuryHeaderRelease {
  Header* header;
  ~MercuryHeaderRelease() {
    if (header) pb_release(Header_fields, header);
  }
};
}  // namespace

MercurySession::MercurySession(std::shared_ptr<TimeProvider> timeProvider)
    : bell::Task("mercury_dispatcher", 4 * 1024, 3, 1) {
  this->timeProvider = timeProvider;
}

MercurySession::~MercurySession() {
  disconnect();
}

void MercurySession::runTask() {
  std::scoped_lock lock(this->isRunningMutex);

  if (!isRunning) {
    connected = false;
    return;
  }

  this->executeEstabilishedCallback = true;
  connected = true;  // the session authenticates before starting this task
  while (isRunning) {
    cspot::Packet packet = {};
    try {
      packet = shanConn->recvPacket();
      CSPOT_LOG(info, "Received packet, command: %d", packet.command);

      if (static_cast<RequestType>(packet.command) == RequestType::PING) {
        timeProvider->syncWithPingPacket(packet.data);

        this->lastPingTimestamp = timeProvider->getSyncedTimestamp();
        this->shanConn->sendPacket(0x49, packet.data);
      } else {
        this->packetQueue.push(packet);
      }
    } catch (const std::runtime_error& e) {
      CSPOT_LOG(error, "Error while receiving packet: %s", e.what());
      connected = false;
      failAllPending();

      if (!isRunning)
        return;

      reconnect();
      continue;
    }
  }
}

void MercurySession::reconnect() {
  std::scoped_lock lock(connectingMutex);

  while (isRunning) {
    try {
      this->conn = nullptr;
      this->shanConn = nullptr;

      this->connectWithRandomAp();
      this->authenticate(this->authBlob);

      CSPOT_LOG(info, "Reconnection successful");
      connected = true;

      BELL_SLEEP_MS(100);

      lastPingTimestamp = timeProvider->getSyncedTimestamp();

      this->executeEstabilishedCallback = true;
      break;
    } catch (...) {
      CSPOT_LOG(error, "Cannot reconnect, will retry in 5s");
      BELL_SLEEP_MS(5000);
    }
  }
}

void MercurySession::setConnectedHandler(
    ConnectionEstabilishedCallback callback) {
  this->connectionReadyCallback = callback;
}

bool MercurySession::triggerTimeout() {
  if (!isRunning)
    return true;
  auto currentTimestamp = timeProvider->getSyncedTimestamp();

  const auto lastPing = lastPingTimestamp.load(std::memory_order_acquire);
  if (currentTimestamp - lastPing > PING_TIMEOUT_MS) {
    CSPOT_LOG(debug, "Reconnection required, no ping received");
    return true;
  }

  return false;
}

void MercurySession::unregister(uint64_t sequenceId) {
  std::scoped_lock lock(callbacksMutex);
  auto callback = this->callbacks.find(sequenceId);

  if (callback != this->callbacks.end()) {
    this->callbacks.erase(callback);
  }
}

void MercurySession::unregisterAudioKey(uint32_t sequenceId) {
  std::scoped_lock lock(callbacksMutex);
  auto callback = this->audioKeyCallbacks.find(sequenceId);

  if (callback != this->audioKeyCallbacks.end()) {
    this->audioKeyCallbacks.erase(callback);
  }
}

void MercurySession::disconnect() {
  CSPOT_LOG(info, "Disconnecting mercury session");
  this->isRunning = false;

  // make sure we have a connection or are not reconnecting
  std::unique_lock connlock(connectingMutex);
  if (conn) conn->close();
  connlock.unlock();

  {
    std::scoped_lock lock(this->isRunningMutex);
  }
  waitTask();
}

bool MercurySession::start() {
  bool expected = false;
  if (!isRunning.compare_exchange_strong(expected, true,
                                         std::memory_order_acq_rel))
    return !taskFailed();
  if (!startTask()) {
    isRunning.store(false, std::memory_order_release);
    connected.store(false, std::memory_order_release);
    return false;
  }
  return true;
}

void MercurySession::onTaskFailure() noexcept {
  isRunning.store(false, std::memory_order_release);
  connected.store(false, std::memory_order_release);
  try { failAllPending(); } catch (...) {}
}

std::string MercurySession::getCountryCode() {
  std::scoped_lock lock(countryCodeMutex);
  return this->countryCode;
}

void MercurySession::handlePacket() {
  Packet packet = {};

  this->packetQueue.wtpop(packet, 200);

  if (executeEstabilishedCallback && this->connectionReadyCallback != nullptr) {
    executeEstabilishedCallback = false;
    this->connectionReadyCallback();
  }

  switch (static_cast<RequestType>(packet.command)) {
    case RequestType::COUNTRY_CODE_RESPONSE: {
      if (packet.data.size() < 2) {
        CSPOT_LOG(error, "Country code response is shorter than two bytes");
        break;
      }
      std::string countryCode(2, '\0');
      memcpy(countryCode.data(), packet.data.data(), 2);
      {
        std::scoped_lock lock(countryCodeMutex);
        this->countryCode = std::move(countryCode);
      }
      CSPOT_LOG(debug, "Received country code %s", getCountryCode().c_str());
      break;
    }
    case RequestType::AUDIO_KEY_FAILURE_RESPONSE:
    case RequestType::AUDIO_KEY_SUCCESS_RESPONSE: {
      // this->lastRequestTimestamp = -1;

      // First four bytes mark the sequence id
      if (packet.data.size() < sizeof(uint32_t)) {
        CSPOT_LOG(error, "Audio key response is shorter than its sequence id");
        break;
      }
      auto seqId = ntohl(extract<uint32_t>(packet.data, 0));

      AudioKeyCallback callback;
      {
        std::scoped_lock lock(callbacksMutex);
        auto it = audioKeyCallbacks.find(seqId);
        if (it != audioKeyCallbacks.end()) {
          callback = std::move(it->second);
          audioKeyCallbacks.erase(it);
        }
      }
      if (callback) {
        const auto success = static_cast<RequestType>(packet.command) ==
                             RequestType::AUDIO_KEY_SUCCESS_RESPONSE;
        callback(success, packet.data);
      }

      break;
    }
    case RequestType::SEND:
    case RequestType::SUB:
    case RequestType::UNSUB: {
      CSPOT_LOG(debug, "Received mercury packet");

      auto response = this->decodeResponse(packet.data);
      MercuryHeaderRelease release{&response.mercuryHeader};
      ResponseCallback callback;
      {
        std::scoped_lock lock(callbacksMutex);
        auto it = callbacks.find(response.sequenceId);
        if (it != callbacks.end()) {
          callback = std::move(it->second);
          callbacks.erase(it);
        }
      }
      if (callback) callback(response);
      break;
    }
    case RequestType::SUBRES: {
      auto response = decodeResponse(packet.data);
      MercuryHeaderRelease release{&response.mercuryHeader};
      if (response.fail || !response.mercuryHeader.uri) {
        CSPOT_LOG(error, "Ignoring malformed Mercury subscription response");
        break;
      }

      auto uri = std::string(response.mercuryHeader.uri);
      ResponseCallback callback;
      {
        std::scoped_lock lock(callbacksMutex);
        auto it = subscriptions.find(uri);
        if (it != subscriptions.end()) callback = it->second;
      }
      if (callback) callback(response);
      break;
    }
    default:
      break;
  }
}

void MercurySession::failAllPending() {
  Response response = {};
  response.fail = true;

  std::unordered_map<uint64_t, ResponseCallback> pendingCallbacks;
  std::unordered_map<std::string, ResponseCallback> pendingSubscriptions;
  std::unordered_map<uint32_t, AudioKeyCallback> pendingAudioKeys;
  {
    std::scoped_lock lock(callbacksMutex);
    pendingCallbacks.swap(callbacks);
    pendingSubscriptions.swap(subscriptions);
    pendingAudioKeys.swap(audioKeyCallbacks);
  }
  for (auto& it : pendingCallbacks) {
    try { if (it.second) it.second(response); } catch (...) {}
  }
  for (auto& it : pendingSubscriptions) {
    try { if (it.second) it.second(response); } catch (...) {}
  }
  for (auto& it : pendingAudioKeys) {
    try { if (it.second) it.second(false, {}); } catch (...) {}
  }
}

MercurySession::Response MercurySession::decodeResponse(
    const std::vector<uint8_t>& data) {
  Response response = {};
  response.parts = {};
  response.fail = true;
  if (data.size() < 15) return response;

  const auto sequenceLength = ntohs(extract<uint16_t>(data, 0));
  if (sequenceLength != sizeof(uint64_t)) return response;
  response.sequenceId = hton64(extract<uint64_t>(data, 2));

  const auto partsNumber = ntohs(extract<uint16_t>(data, 11));
  const auto headerSize = ntohs(extract<uint16_t>(data, 13));
  if (partsNumber == 0 || headerSize > data.size() - 15) return response;

  const auto headerEnd = static_cast<size_t>(15) + headerSize;
  std::vector<uint8_t> headerBytes(data.begin() + 15,
                                   data.begin() + headerEnd);
  size_t pos = headerEnd;
  while (pos < data.size()) {
    if (data.size() - pos < sizeof(uint16_t)) return response;
    const auto partSize = ntohs(extract<uint16_t>(data, pos));
    pos += sizeof(uint16_t);
    if (partSize > data.size() - pos) return response;
    response.parts.emplace_back(data.begin() + pos,
                                data.begin() + pos + partSize);
    pos += partSize;
  }
  if (response.parts.size() + 1 != partsNumber)
    return response;
  if (!pbDecode(response.mercuryHeader, Header_fields, headerBytes)) {
    pb_release(Header_fields, &response.mercuryHeader);
    response.mercuryHeader = {};
    return response;
  }
  response.fail = false;

  return response;
}

uint64_t MercurySession::executeSubscription(RequestType method,
                                             const std::string& uri,
                                             ResponseCallback callback,
                                             ResponseCallback subscription,
                                             DataParts& payload) {

  // make sure we are not reconnecting or stopped
  std::scoped_lock lock(connectingMutex);
  if (!isRunning) return 0;
  if (payload.size() >= std::numeric_limits<uint16_t>::max())
    throw std::length_error("Too many Spotify Mercury payload parts");
  for (const auto& part : payload) {
    if (part.size() > std::numeric_limits<uint16_t>::max())
      throw std::length_error("Spotify Mercury payload part is too large");
  }

  CSPOT_LOG(debug, "Executing Mercury Request, type %s",
            RequestTypeMap.at(method).c_str());

  // Encode header
  pbPutString(uri, tempMercuryHeader.uri, sizeof tempMercuryHeader.uri);
  pbPutString(RequestTypeMap.at(method), tempMercuryHeader.method,
              sizeof tempMercuryHeader.method);

  tempMercuryHeader.has_method = true;
  tempMercuryHeader.has_uri = true;

  // GET and SEND are actually the same. Therefore the override
  // The difference between them is only in header's method
  if (method == RequestType::GET) {
    method = RequestType::SEND;
  }

  auto headerBytes = pbEncode(Header_fields, &tempMercuryHeader);
  if (headerBytes.size() > std::numeric_limits<uint16_t>::max())
    throw std::length_error("Spotify Mercury header is too large");

  size_t encodedSize = 15 + headerBytes.size();
  if (encodedSize > std::numeric_limits<uint16_t>::max())
    throw std::length_error("Spotify Mercury request exceeds packet limit");
  for (const auto& part : payload) {
    if (part.size() > std::numeric_limits<uint16_t>::max() - 2u ||
        encodedSize > std::numeric_limits<uint16_t>::max() - 2u - part.size())
      throw std::length_error("Spotify Mercury request exceeds packet limit");
    encodedSize += 2 + part.size();
  }
  // Structure: [Sequence size] [SequenceId] [0x1] [Payloads number]
  // [Header size] [Header] [Payloads (size + data)]

  // Pack sequenceId
  auto sequenceIdBytes = pack<uint64_t>(hton64(this->sequenceId));
  auto sequenceSizeBytes = pack<uint16_t>(htons(sequenceIdBytes.size()));

  sequenceIdBytes.insert(sequenceIdBytes.begin(), sequenceSizeBytes.begin(),
                         sequenceSizeBytes.end());
  sequenceIdBytes.push_back(0x01);

  auto payloadNum = pack<uint16_t>(htons(payload.size() + 1));
  sequenceIdBytes.insert(sequenceIdBytes.end(), payloadNum.begin(),
                         payloadNum.end());

  auto headerSizePayload = pack<uint16_t>(htons(headerBytes.size()));
  sequenceIdBytes.insert(sequenceIdBytes.end(), headerSizePayload.begin(),
                         headerSizePayload.end());
  sequenceIdBytes.insert(sequenceIdBytes.end(), headerBytes.begin(),
                         headerBytes.end());

  // Encode all the payload parts
  for (int x = 0; x < payload.size(); x++) {
    headerSizePayload = pack<uint16_t>(htons(payload[x].size()));
    sequenceIdBytes.insert(sequenceIdBytes.end(), headerSizePayload.begin(),
                           headerSizePayload.end());
    sequenceIdBytes.insert(sequenceIdBytes.end(), payload[x].begin(),
                           payload[x].end());
  }

  if (sequenceIdBytes.size() > std::numeric_limits<uint16_t>::max())
    throw std::length_error("Spotify Mercury request exceeds packet limit");

  // Register before sending so a fast response cannot beat callback setup.
  const uint64_t requestSequence = this->sequenceId++;
  try {
    std::scoped_lock callbackLock(callbacksMutex);
    callbacks.insert_or_assign(requestSequence, callback);
    if (method == RequestType::SUB)
      subscriptions.insert_or_assign(uri, subscription);
  } catch (...) {
    std::scoped_lock callbackLock(callbacksMutex);
    callbacks.erase(requestSequence);
    throw;
  }

  try {
    this->shanConn->sendPacket(
        static_cast<std::underlying_type<RequestType>::type>(method),
        sequenceIdBytes);
  } catch (...) {
    std::scoped_lock callbackLock(callbacksMutex);
    callbacks.erase(requestSequence);
    return 0;
  }

  return requestSequence;
}

uint32_t MercurySession::requestAudioKey(const std::vector<uint8_t>& trackId,
                                         const std::vector<uint8_t>& fileId,
                                         AudioKeyCallback audioCallback) {
  // make sure we are not reconnecting or stopped
  std::scoped_lock lock(connectingMutex);
  if (!isRunning) return 0;

  // Structure: [FILEID] [TRACKID] [4 BYTES SEQUENCE ID] [0x00, 0x00]
  const uint32_t requestSequence = this->audioKeySequence++;
  auto buffer = fileId;
  buffer.insert(buffer.end(), trackId.begin(), trackId.end());
  auto audioKeySequenceBuffer = pack<uint32_t>(htonl(requestSequence));
  buffer.insert(buffer.end(), audioKeySequenceBuffer.begin(),
                audioKeySequenceBuffer.end());
  auto suffix = std::vector<uint8_t>({0x00, 0x00});
  buffer.insert(buffer.end(), suffix.begin(), suffix.end());

  if (buffer.size() > std::numeric_limits<uint16_t>::max()) return 0;

  // Store callback only after all request-buffer allocations have succeeded.
  {
    std::scoped_lock callbackLock(callbacksMutex);
    audioKeyCallbacks.insert_or_assign(requestSequence, audioCallback);
  }

  // Used for broken connection detection
  // this->lastRequestTimestamp = timeProvider->getSyncedTimestamp();
  try {
    this->shanConn->sendPacket(
        static_cast<uint8_t>(RequestType::AUDIO_KEY_REQUEST_COMMAND), buffer);
  } catch (...) {
    std::scoped_lock callbackLock(callbacksMutex);
    audioKeyCallbacks.erase(requestSequence);
    return 0;
  }
  return requestSequence;
}
