#include "PlainConnection.h"

#ifndef _WIN32
#include <netdb.h>  // for addrinfo, freeaddrinfo, getaddrinfo
#include <netdb.h>
#include <netinet/in.h>   // for IPPROTO_IP, IPPROTO_TCP
#include <netinet/tcp.h>  // for TCP_NODELAY
#include <sys/errno.h>    // for EAGAIN, EINTR, ETIMEDOUT, errno
#include <sys/socket.h>   // for setsockopt, connect, recv, send, shutdown
#include <sys/time.h>     // for timeval
#include <cstring>        // for memset
#include <stdexcept>      // for runtime_error
#else
#include <ws2tcpip.h>
#endif
#include "BellLogger.h"  // for AbstractLogger
#include "Logger.h"      // for CSPOT_LOG
#include "Packet.h"      // for cspot
#include "Utils.h"       // for extract, pack

using namespace cspot;

static int getErrno() {
#ifdef _WIN32
  int code = WSAGetLastError();
  if (code == WSAETIMEDOUT)
    return ETIMEDOUT;
  if (code == WSAEINTR)
    return EINTR;
  return code;
#else
  return errno;
#endif
}

PlainConnection::PlainConnection() {
  this->apSock.store(-1, std::memory_order_relaxed);
};

PlainConnection::~PlainConnection() {
  this->close();
};

void PlainConnection::connect(const std::string& apAddress) {
  struct addrinfo h, *airoot = nullptr, *ai;
  const auto separator = apAddress.find(":");
  if (separator == std::string::npos || separator == 0 ||
      separator + 1 >= apAddress.size())
    throw std::runtime_error("Invalid Spotify access point address");
  close();
  std::string hostname = apAddress.substr(0, separator);
  std::string portStr = apAddress.substr(separator + 1);
  memset(&h, 0, sizeof(h));
  h.ai_family = AF_INET;
  h.ai_socktype = SOCK_STREAM;
  h.ai_protocol = IPPROTO_IP;

  // Lookup host
  if (getaddrinfo(hostname.c_str(), portStr.c_str(), &h, &airoot)) {
    CSPOT_LOG(error, "getaddrinfo failed");
    throw std::runtime_error("Could not resolve Spotify access point");
  }

  // find the right ai, connect to server
  bool connected = false;
  for (ai = airoot; ai; ai = ai->ai_next) {
    if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6)
      continue;

    const int sock = static_cast<int>(
        socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol));
    if (sock < 0)
      continue;

    if (::connect(sock, (struct sockaddr*)ai->ai_addr,
                  ai->ai_addrlen) != -1) {
#ifdef _WIN32
      uint32_t tv = 3000;
#else
      struct timeval tv;
      tv.tv_sec = 3;
      tv.tv_usec = 0;
#endif
      setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv,
                 sizeof tv);
      setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv,
                 sizeof tv);
#ifdef SO_NOSIGPIPE
      int noSigPipe = 1;
      setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, (const char*)&noSigPipe,
                 sizeof noSigPipe);
#endif

      int flag = 1;
      setsockopt(sock, /* socket affected */
                 IPPROTO_TCP,  /* set option at TCP level */
                 TCP_NODELAY,  /* name of option */
                 (char*)&flag, /* the cast is historical cruft */
                 sizeof(int)); /* length of option value */
      this->apSock.store(sock, std::memory_order_release);
      connected = true;
      break;
    }

#ifdef _WIN32
    closesocket(sock);
#else
    ::close(sock);
#endif
  }

  freeaddrinfo(airoot);
  if (!connected)
    throw std::runtime_error("Can't connect to Spotify servers");
  CSPOT_LOG(debug, "Connected to spotify server");
}

std::vector<uint8_t> PlainConnection::recvPacket() {
  // Read packet size
  std::vector<uint8_t> packetBuffer(4);
  readBlock(packetBuffer.data(), 4);
  uint32_t packetSize = ntohl(extract<uint32_t>(packetBuffer, 0));
  constexpr uint32_t kMaxPlainPacket = 8u * 1024u * 1024u;
  if (packetSize < sizeof(uint32_t) || packetSize > kMaxPlainPacket)
    throw std::runtime_error("Invalid Spotify packet length");

  packetBuffer.resize(packetSize, 0);

  // Read actual data
  readBlock(packetBuffer.data() + 4, packetSize - 4);

  return packetBuffer;
}

std::vector<uint8_t> PlainConnection::sendPrefixPacket(
    const std::vector<uint8_t>& prefix, const std::vector<uint8_t>& data) {
  // Calculate full packet length
  uint32_t actualSize = prefix.size() + data.size() + sizeof(uint32_t);

  // Packet structure [PREFIX] + [SIZE] +  [DATA]
  auto sizeRaw = pack<uint32_t>(htonl(actualSize));
  sizeRaw.insert(sizeRaw.begin(), prefix.begin(), prefix.end());
  sizeRaw.insert(sizeRaw.end(), data.begin(), data.end());

  // Actually write it to the server
  writeBlock(sizeRaw);

  return sizeRaw;
}

void PlainConnection::readBlock(const uint8_t* dst, size_t size) {
  ssize_t n, idx = 0;
  int retries = 0;
  const int sock = apSock.load(std::memory_order_acquire);
  if (sock < 0) throw std::runtime_error("Spotify connection is closed");

  while (idx < size) {
    n = recv(sock, (char*)&dst[idx], size - idx, 0);
    if (n == 0) throw std::runtime_error("Spotify connection closed by peer");
    if (n < 0) {
      switch (getErrno()) {
        case EAGAIN:
        case ETIMEDOUT:
          if (timeoutHandler()) {
            CSPOT_LOG(error, "Connection lost, will need to reconnect...");
            throw std::runtime_error("Reconnection required");
          }
          continue;
        case EINTR:
          continue;
        default:
          if (retries++ > 4)
            throw std::runtime_error("Error in read");
          continue;
      }
    }
    idx += n;
  }
}

size_t PlainConnection::writeBlock(const std::vector<uint8_t>& data) {
  unsigned int idx = 0;
  ssize_t n;

  int retries = 0;
  const int sock = apSock.load(std::memory_order_acquire);
  if (sock < 0) throw std::runtime_error("Spotify connection is closed");

  while (idx < data.size()) {
#ifdef MSG_NOSIGNAL
    constexpr int sendFlags = MSG_NOSIGNAL;
#else
    constexpr int sendFlags = 0;
#endif
    n = send(sock, (char*)&data[idx],
             data.size() - idx < 64 ? data.size() - idx : 64, sendFlags);
    if (n == 0) throw std::runtime_error("Spotify connection closed while sending");
    if (n < 0) {
      switch (getErrno()) {
        case EAGAIN:
        case ETIMEDOUT:
          if (timeoutHandler()) {
            throw std::runtime_error("Reconnection required");
          }
          continue;
        case EINTR:
          continue;
        default:
          if (retries++ > 4)
            throw std::runtime_error("Error in write");
          continue;
      }
    }
    idx += n;
  }

  return data.size();
}

void PlainConnection::close() {
  const int sock = apSock.exchange(-1, std::memory_order_acq_rel);
  if (sock < 0) return;

  CSPOT_LOG(info, "Closing socket...");
  shutdown(sock, SHUT_RDWR);
#ifdef _WIN32
  closesocket(sock);
#else
  ::close(sock);
#endif
}
