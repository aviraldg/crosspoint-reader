#include <Arduino.h>
#include <HalPowerManager.h>
#include <Logging.h>
#include <Memory.h>
#include <PlaydateRuntime.h>
#include <SecureClient.h>

extern "C" {
#include <pd_api.h>
}

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace playdate_net {

struct SocketState {
  TCPConnection* conn = nullptr;
  uint32_t reqId = 0;
  std::string host;
  uint16_t port = 0;
  bool useSsl = false;
  std::unique_ptr<uint8_t[]> readBuf;
  size_t bufPos = 0;
  size_t bufLen = 0;
  size_t bytesWritten = 0;
  size_t bytesRead = 0;
  unsigned long startedAtMs = 0;
  unsigned long lastPumpMs = 0;
  volatile unsigned long closeAtMs = 0;
  bool closeIssued = false;
  bool eofReached = false;
  bool hasError = false;
  bool drainedAfterClose = false;
  volatile PDNetErr openErr = NET_OK;
  volatile PDNetErr closeErr = NET_OK;
  volatile bool openDone = false;
  volatile bool connectionClosed = false;
  volatile bool retired = false;
};

}  // namespace playdate_net

namespace {

using playdate_net::SocketState;

constexpr size_t kReadChunkSize = 2048;
constexpr int kTcpSocketBufferBytes = 65536;
constexpr size_t kWriteChunkSize = 4096;
constexpr size_t kMaxAbandonedAccessEntries = 8;
constexpr uint32_t kActiveReadYieldIntervalMs = 25;
// Playdate SDK 3.x inserted 'Connection timed out' at -18 and shifted 'Connection closed'
// to -19 in the runtime while pd_api_network.h still lists NET_CONNECTION_CLOSED = -18.
constexpr int kPdSdk3ConnectionClosed = -19;
constexpr int32_t kClosedReapDelayMs = 20;
constexpr int32_t kBurstCloseFallbackMs = 500;
constexpr int32_t kClosePendingFallbackMs = 1500;
constexpr size_t kRetiredBurstThreshold = 3;
constexpr size_t kMaxHardwareTcpSlots = 4;
constexpr size_t kMaxHardwareSslSlots = 2;

uint32_t gTotalRequests = 0;
uint32_t gActiveConnections = 0;
uint32_t gReapedConnections = 0;
uint32_t gFailedRequests = 0;
bool gGlobalNetworkAccessAllowed = false;

class ScopedBool {
 public:
  explicit ScopedBool(bool& flag) : flag_(flag), prev_(flag) { flag_ = true; }
  ~ScopedBool() { flag_ = prev_; }
  ScopedBool(const ScopedBool&) = delete;
  ScopedBool& operator=(const ScopedBool&) = delete;

 private:
  bool& flag_;
  bool prev_;
};

constexpr bool isNetClosedCode(int err) {
  return err == kPdSdk3ConnectionClosed || err == static_cast<int>(NET_CONNECTION_CLOSED);
}

const char* netErrName(PDNetErr err) {
  if (static_cast<int>(err) == kPdSdk3ConnectionClosed) {
    return "CLOSED";
  }
  switch (err) {
    case NET_OK:
      return "OK";
    case NET_NO_DEVICE:
      return "NO_DEVICE";
    case NET_BUSY:
      return "BUSY";
    case NET_WRITE_ERROR:
      return "WRITE_ERR";
    case NET_WRITE_BUSY:
      return "WRITE_BUSY";
    case NET_WRITE_TIMEOUT:
      return "WRITE_TIMEOUT";
    case NET_READ_ERROR:
      return "READ_ERR";
    case NET_READ_BUSY:
      return "READ_BUSY";
    case NET_READ_TIMEOUT:
      return "READ_TIMEOUT";
    case NET_READ_OVERFLOW:
      return "READ_OVERFLOW";
    case NET_FRAME_ERROR:
      return "FRAME_ERR";
    case NET_BAD_RESPONSE:
      return "BAD_RESP";
    case NET_ERROR_RESPONSE:
      return "ERR_RESP";
    case NET_RESET_TIMEOUT:
      return "RESET_TIMEOUT";
    case NET_BUFFER_TOO_SMALL:
      return "BUF_SMALL";
    case NET_UNEXPECTED_RESPONSE:
      return "UNEXPECTED_RESP";
    case NET_NOT_CONNECTED_TO_AP:
      return "NO_AP";
    case NET_NOT_IMPLEMENTED:
      return "UNIMPL";
    case NET_CONNECTION_CLOSED:
      return "CLOSED_OR_TIMEOUT";
  }
  return "UNKNOWN";
}

const char* wifiStatusName(PlaydateAPI* pd) {
  if (!pd || !pd->network || !pd->network->getStatus) return "unknown";
  switch (pd->network->getStatus()) {
    case kWifiNotConnected:
      return "disconnected";
    case kWifiConnected:
      return "connected";
    case kWifiNotAvailable:
      return "unavailable";
  }
  return "unknown";
}

void paceIdleNetworkWait(PlaydateAPI* pd) {
  if (pd && pd->system && pd->system->delay) {
    pd->system->delay(2);
  }
  playdate_hal::pumpMainLoop();
}

struct AccessWaitState {
  volatile bool decided = false;
  volatile bool allowed = false;
  volatile bool abandoned = false;
};

// Retains timed-out or aborted requestAccess contexts until Playdate OS delivers
// onAccessResponse (or the game terminates), avoiding UAF on userdata.
std::vector<std::unique_ptr<AccessWaitState>>& abandonedAccessContexts() {
  static std::vector<std::unique_ptr<AccessWaitState>> list;
  return list;
}

void onAccessResponse(bool allowed, void* userdata) {
  auto* state = static_cast<AccessWaitState*>(userdata);
  if (!state) return;
  state->allowed = allowed;
  state->decided = true;
  if (state->abandoned) {
    auto& abandoned = abandonedAccessContexts();
    auto it = std::find_if(abandoned.begin(), abandoned.end(),
                           [state](const std::unique_ptr<AccessWaitState>& p) { return p.get() == state; });
    if (it != abandoned.end()) {
      abandoned.erase(it);
    }
  }
}

bool ensureNetworkAccess(const char* host, uint16_t port, bool useSsl, uint32_t timeoutMs,
                         const WiFiClient::AbortCallback& shouldAbort, bool& abortedOut) {
  PlaydateAPI* pd = playdate_hal::pd();
  if (!pd || !pd->network || !pd->network->tcp || !host || host[0] == '\0') return false;
  if (gGlobalNetworkAccessAllowed) return true;

  auto waitState = makeUniqueNoThrow<AccessWaitState>();
  if (!waitState) {
    LOG_ERR("NET", "OOM allocating AccessWaitState (%u bytes)", static_cast<unsigned>(sizeof(AccessWaitState)));
    return false;
  }

  // Request global TCP/TLS permission (server=nullptr, port=0 -> "net+") once so all
  // catalog, font, OPDS, KOReader, and CDN redirect hosts are authorized cleanly.
  const accessReply status = pd->network->tcp->requestAccess(nullptr, 0, false, "CrossPoint network access",
                                                             onAccessResponse, waitState.get());
  if (status == kAccessAllow) {
    gGlobalNetworkAccessAllowed = true;
    return true;
  }
  if (status == kAccessDeny) {
    LOG_ERR("NET", "Access denied by Playdate OS for %s:%u (ssl=%d)", host, static_cast<unsigned>(port),
            useSsl ? 1 : 0);
    return false;
  }

  LOG_INF("NET", "Waiting for Playdate OS network permission (initial target %s:%u)", host,
          static_cast<unsigned>(port));
  const unsigned long deadline = millis() + std::max<uint32_t>(timeoutMs, 30000U);
  while (!waitState->decided) {
    if (shouldAbort && shouldAbort()) {
      abortedOut = true;
      break;
    }
    if (static_cast<int32_t>(millis() - deadline) >= 0) {
      LOG_ERR("NET", "Timed out waiting for network permission for %s:%u", host, static_cast<unsigned>(port));
      break;
    }
    paceIdleNetworkWait(pd);
  }

  if (!waitState->decided) {
    waitState->abandoned = true;
    auto& abandoned = abandonedAccessContexts();
    if (abandoned.size() >= kMaxAbandonedAccessEntries) {
      auto doneIt = std::find_if(abandoned.begin(), abandoned.end(),
                                 [](const std::unique_ptr<AccessWaitState>& p) { return p->decided; });
      if (doneIt != abandoned.end()) {
        abandoned.erase(doneIt);
      }
    }
    if (abandoned.size() < kMaxAbandonedAccessEntries) {
      abandoned.push_back(std::move(waitState));
    }
    return false;
  }

  const bool allowed = waitState->allowed;
  if (allowed) {
    gGlobalNetworkAccessAllowed = true;
  } else {
    LOG_ERR("NET", "User denied network access for %s:%u", host, static_cast<unsigned>(port));
  }
  return allowed;
}

void onTcpOpen(TCPConnection* conn, PDNetErr err, void* userdata) {
  (void)conn;
  auto* state = static_cast<SocketState*>(userdata);
  if (!state) return;
  state->openErr = err;
  state->openDone = true;
}

void onTcpConnectionClosed(TCPConnection* conn, PDNetErr err) {
  if (!conn) return;
  PlaydateAPI* pd = playdate_hal::pd();
  if (!pd || !pd->network || !pd->network->tcp) return;
  auto* state = static_cast<SocketState*>(pd->network->tcp->getUserdata(conn));
  if (!state) return;
  state->closeErr = err;
  state->closeAtMs = millis();
  state->connectionClosed = true;
}

struct RetiredConnection {
  TCPConnection* conn;
  std::unique_ptr<SocketState> state;
  unsigned long closedAtMs;
};

std::vector<RetiredConnection>& retiredConnections() {
  static std::vector<RetiredConnection> list;
  return list;
}

std::vector<WiFiClient*>& openClients() {
  static std::vector<WiFiClient*> list;
  return list;
}

void registerOpenClient(WiFiClient* client) {
  auto& list = openClients();
  if (std::find(list.begin(), list.end(), client) == list.end()) {
    list.push_back(client);
  }
}

void unregisterOpenClient(WiFiClient* client) {
  auto& list = openClients();
  auto it = std::find(list.begin(), list.end(), client);
  if (it != list.end()) {
    list.erase(it);
    if (list.empty()) {
      shrinkToFit(list);
    }
  }
}

size_t countUnreapedConnections(bool sslOnly) {
  const auto& active = openClients();
  const auto& retired = retiredConnections();
  const auto openCount =
      std::count_if(active.begin(), active.end(), [sslOnly](const WiFiClient* c) { return !sslOnly || c->isSsl(); });
  const auto retiredCount = std::count_if(retired.begin(), retired.end(), [sslOnly](const RetiredConnection& r) {
    return !sslOnly || (r.state && r.state->useSsl);
  });
  return static_cast<size_t>(openCount + retiredCount);
}

bool evictOneIdleClient(bool preferSsl, const WiFiClient* exclude) {
  const auto& list = openClients();
  WiFiClient* victim = nullptr;
  for (WiFiClient* c : list) {
    if (c == exclude || !c->isIdle()) continue;
    if (preferSsl && c->isSsl()) {
      victim = c;
      break;
    }
    if (!victim) {
      victim = c;
    }
  }
  if (!victim) return false;
  victim->stop();
  return true;
}

void retireSocketState(PlaydateAPI* pd, std::unique_ptr<SocketState> state, const char* reason, bool countFailure) {
  if (!state || !state->conn) return;
  TCPConnection* conn = state->conn;
  state->conn = nullptr;

  if (countFailure) {
    ++gFailedRequests;
  }

  const PDNetErr finalErr =
      (pd && pd->network && pd->network->tcp && pd->network->tcp->getError) ? pd->network->tcp->getError(conn) : NET_OK;
  const unsigned long now = millis();
  const unsigned long elapsedMs = now - state->startedAtMs;
  const playdate_hal::HeapTelemetry heap = playdate_hal::getHeapTelemetry();
  LOG_INF("NET",
          "req #%u END reason=%s tx=%u rx=%u err=%d netErr=%d(%s) openDone=%d closed=%d "
          "ms=%lu heapLive=%u stackPeak=%u",
          static_cast<unsigned>(state->reqId), reason, static_cast<unsigned>(state->bytesWritten),
          static_cast<unsigned>(state->bytesRead), state->hasError ? 1 : 0, static_cast<int>(finalErr),
          netErrName(finalErr), state->openDone ? 1 : 0, state->connectionClosed ? 1 : 0, elapsedMs,
          static_cast<unsigned>(heap.liveBytes), static_cast<unsigned>(playdate_hal::getFiberStackPeakUsedBytes()));

  state->retired = true;
  state->readBuf.reset();
  if (pd && pd->network && pd->network->tcp && state->openDone) {
    if (state->openErr != NET_OK) {
      state->connectionClosed = true;
      if (state->closeAtMs == 0) state->closeAtMs = now;
    } else if (!state->connectionClosed) {
      pd->network->tcp->close(conn);
      state->closeIssued = true;
      state->closeAtMs = now;
    }
  }
  if (gActiveConnections > 0) {
    --gActiveConnections;
  }
  retiredConnections().push_back(RetiredConnection{conn, std::move(state), now});
}

void reapRetiredConnectionsImpl(PlaydateAPI* pd, bool forceAll) {
  if (forceAll) {
    while (evictOneIdleClient(/*preferSsl=*/true, /*exclude=*/nullptr)) {
    }
  }
  if (!pd || !pd->network || !pd->network->tcp) {
    if (forceAll) {
      auto& list = retiredConnections();
      auto it = list.begin();
      while (it != list.end()) {
        if (it->state && !it->state->openDone) {
          ++it;
          continue;
        }
        it = list.erase(it);
      }
    }
    return;
  }
  auto& list = retiredConnections();
  if (list.empty()) return;

  const unsigned long now = millis();
  const bool burstPressure = list.size() >= kRetiredBurstThreshold;
  auto it = list.begin();
  while (it != list.end()) {
    // Never release conn or free state while an async tcp->open callback is still pending.
    if (it->state && !it->state->openDone) {
      ++it;
      continue;
    }

    if (it->state && it->state->openErr != NET_OK) {
      it->state->connectionClosed = true;
    } else if (it->state && !it->state->connectionClosed && !it->state->closeIssued) {
      // An aborted/timed-out tcp->open completed with NET_OK after retirement; close it now.
      pd->network->tcp->close(it->conn);
      it->state->closeIssued = true;
      it->state->closeAtMs = now;
      if (!forceAll) {
        ++it;
        continue;
      }
    }

    const unsigned long refMs =
        (it->state && it->state->closeAtMs != 0) ? static_cast<unsigned long>(it->state->closeAtMs) : it->closedAtMs;
    const int32_t ageMs = static_cast<int32_t>(now - refMs);
    const bool closedConfirmed = !it->state || it->state->connectionClosed;
    const bool closeIssued = it->state && it->state->closeIssued;
    const int32_t fallbackMs = burstPressure ? kBurstCloseFallbackMs : kClosePendingFallbackMs;
    const uint32_t reqId = it->state ? it->state->reqId : 0;

    if (forceAll || (closedConfirmed && ageMs >= kClosedReapDelayMs) || (closeIssued && ageMs >= fallbackMs)) {
      if (forceAll && it->state && !it->state->connectionClosed && !it->state->closeIssued) {
        pd->network->tcp->close(it->conn);
      }
      // Clear userdata only: Playdate SDK's TCP close dispatcher calls the callback pointer without a NULL check.
      pd->network->tcp->setUserdata(it->conn, nullptr);
      pd->network->tcp->release(it->conn);
      ++gReapedConnections;
      it = list.erase(it);
      const playdate_hal::HeapTelemetry heap = playdate_hal::getHeapTelemetry();
      LOG_INF("NET", "req #%u REAP age=%ldms closed=%d closeIssued=%d retiredLeft=%u heapLive=%u",
              static_cast<unsigned>(reqId), static_cast<long>(ageMs), closedConfirmed ? 1 : 0, closeIssued ? 1 : 0,
              static_cast<unsigned>(list.size()), static_cast<unsigned>(heap.liveBytes));
    } else {
      ++it;
    }
  }
  if (list.empty()) {
    shrinkToFit(list);
  }
}

}  // namespace

WiFiClient::~WiFiClient() { stop(); }

bool WiFiClient::isSsl() const { return state_ && state_->useSsl; }

int WiFiClient::connect(IPAddress ip, uint16_t port) {
  const String host = ip.toString();
  bool aborted = false;
  return connectPlaydate(host.c_str(), port, /*useSsl=*/false, nullptr, aborted);
}

int WiFiClient::connect(const char* host, uint16_t port) {
  bool aborted = false;
  return connectPlaydate(host, port, /*useSsl=*/false, nullptr, aborted);
}

int WiFiClient::connectPlaydate(const char* host, uint16_t port, bool useSsl, const AbortCallback& shouldAbort,
                                bool& abortedOut) {
  abortedOut = false;
  stop();

  if (shouldAbort && shouldAbort()) {
    abortedOut = true;
    return 0;
  }
  if (!host || host[0] == '\0' || port == 0) {
    ++gFailedRequests;
    return 0;
  }

  PlaydateAPI* pd = playdate_hal::pd();
  if (!pd || !pd->network || !pd->network->tcp) {
    ++gFailedRequests;
    return 0;
  }

  ScopedBool ioGuard(inIo_);
  HalPowerManager::Lock powerLock;
  reapRetiredConnectionsImpl(pd, /*forceAll=*/false);

  const uint32_t rawTimeoutMs = connectTimeoutMs_ > 0 ? connectTimeoutMs_ : static_cast<uint32_t>(getTimeout());
  const bool wifiCold = pd->network->getStatus && pd->network->getStatus() != kWifiConnected;
  const uint32_t minTimeoutMs = wifiCold ? 30000U : 1000U;
  const uint32_t effectiveTimeoutMs =
      std::clamp<uint32_t>(std::max<uint32_t>(rawTimeoutMs, minTimeoutMs), 1000U, 60000U);
  if (!ensureNetworkAccess(host, port, useSsl, effectiveTimeoutMs, shouldAbort, abortedOut)) {
    if (!abortedOut) ++gFailedRequests;
    return 0;
  }

  const unsigned long overallConnectDeadline = millis() + effectiveTimeoutMs;
  int connectTimeoutRetries = 0;

  for (;;) {
    if (shouldAbort && shouldAbort()) {
      abortedOut = true;
      return 0;
    }
    const int32_t remMs = static_cast<int32_t>(overallConnectDeadline - millis());
    if (remMs <= 0) {
      ++gFailedRequests;
      return 0;
    }
    const uint32_t attemptConnectMs = std::min<uint32_t>(static_cast<uint32_t>(remMs), 15000U);

    if (retiredConnections().size() >= kRetiredBurstThreshold || (useSsl && !retiredConnections().empty())) {
      delay(25);
      reapRetiredConnectionsImpl(pd, /*forceAll=*/false);
    }
    if ((useSsl && countUnreapedConnections(/*sslOnly=*/true) >= kMaxHardwareSslSlots) ||
        countUnreapedConnections(/*sslOnly=*/false) >= kMaxHardwareTcpSlots) {
      if (evictOneIdleClient(/*preferSsl=*/useSsl, /*exclude=*/this)) {
        delay(25);
        reapRetiredConnectionsImpl(pd, /*forceAll=*/false);
      }
    }

    auto state = makeUniqueNoThrow<SocketState>();
    if (!state) {
      ++gFailedRequests;
      LOG_ERR("NET", "OOM allocating SocketState (%u bytes)", static_cast<unsigned>(sizeof(SocketState)));
      return 0;
    }
    state->readBuf = makeUniqueNoThrow<uint8_t[]>(kReadChunkSize);
    if (!state->readBuf) {
      ++gFailedRequests;
      LOG_ERR("NET", "OOM allocating %u-byte TCP read buffer", static_cast<unsigned>(kReadChunkSize));
      return 0;
    }
    state->host = host;
    state->port = port;
    state->useSsl = useSsl;
    state->lastPumpMs = millis();

    TCPConnection* conn = pd->network->tcp->newConnection(state->host.c_str(), static_cast<int>(port), useSsl);
    if (!conn) {
      if ((!retiredConnections().empty() || evictOneIdleClient(/*preferSsl=*/useSsl, /*exclude=*/this)) &&
          static_cast<int32_t>(overallConnectDeadline - millis()) > 50) {
        delay(25);
        reapRetiredConnectionsImpl(pd, /*forceAll=*/false);
        continue;
      }
      ++gFailedRequests;
      LOG_ERR("NET", "newConnection failed for %s:%u (ssl=%d, retired=%u)", state->host.c_str(),
              static_cast<unsigned>(port), useSsl ? 1 : 0, static_cast<unsigned>(retiredConnections().size()));
      return 0;
    }

    state->conn = conn;
    state->reqId = ++gTotalRequests;
    state->startedAtMs = millis();
    ++gActiveConnections;

    {
      const playdate_hal::HeapTelemetry heap = playdate_hal::getHeapTelemetry();
      LOG_INF("NET", "req #%u START %s://%s:%u wifi=%s timeout=%ums active=%u retired=%u heapLive=%u",
              static_cast<unsigned>(state->reqId), useSsl ? "https" : "http", state->host.c_str(),
              static_cast<unsigned>(port), wifiStatusName(pd), static_cast<unsigned>(attemptConnectMs),
              static_cast<unsigned>(gActiveConnections), static_cast<unsigned>(retiredConnections().size()),
              static_cast<unsigned>(heap.liveBytes));
    }

    if (pd->network->tcp->setReadBufferSize) {
      pd->network->tcp->setReadBufferSize(conn, kTcpSocketBufferBytes);
    }
    pd->network->tcp->setUserdata(conn, state.get());
    pd->network->tcp->setConnectTimeout(conn, static_cast<int>(attemptConnectMs));
    pd->network->tcp->setReadTimeout(conn, 0);
    pd->network->tcp->setConnectionClosedCallback(conn, onTcpConnectionClosed);

    const uint32_t reqId = state->reqId;
    const PDNetErr openCallErr = pd->network->tcp->open(conn, onTcpOpen, state.get());
    if (openCallErr != NET_OK) {
      state->openErr = openCallErr;
      state->openDone = true;
      state->connectionClosed = true;
      state->closeAtMs = millis();
      const bool canRetry = openCallErr == NET_BUSY && static_cast<int32_t>(overallConnectDeadline - millis()) > 50;
      retireSocketState(pd, std::move(state), "open_err", /*countFailure=*/!canRetry);
      if (canRetry) {
        evictOneIdleClient(/*preferSsl=*/useSsl, /*exclude=*/this);
        delay(25);
        reapRetiredConnectionsImpl(pd, /*forceAll=*/false);
        continue;
      }
      LOG_ERR("NET", "req #%u tcp->open failed: netErr=%d(%s)", static_cast<unsigned>(reqId),
              static_cast<int>(openCallErr), netErrName(openCallErr));
      return 0;
    }

    const unsigned long openDeadline = millis() + attemptConnectMs;
    bool openTimedOut = false;
    while (!state->openDone) {
      if (shouldAbort && shouldAbort()) {
        abortedOut = true;
        retireSocketState(pd, std::move(state), "open_abort", /*countFailure=*/false);
        return 0;
      }
      if (static_cast<int32_t>(millis() - openDeadline) >= 0) {
        openTimedOut = true;
        break;
      }
      paceIdleNetworkWait(pd);
      state->lastPumpMs = millis();
    }

    if (openTimedOut) {
      const bool canRetry = connectTimeoutRetries == 0 && effectiveTimeoutMs >= 30000U &&
                            static_cast<int32_t>(overallConnectDeadline - millis()) >= 5000;
      retireSocketState(pd, std::move(state), "open_timeout", /*countFailure=*/!canRetry);
      if (canRetry) {
        ++connectTimeoutRetries;
        LOG_INF("NET", "req #%u connect timed out after %ums; retrying once", static_cast<unsigned>(reqId),
                static_cast<unsigned>(attemptConnectMs));
        delay(50);
        reapRetiredConnectionsImpl(pd, /*forceAll=*/false);
        continue;
      }
      LOG_ERR("NET", "req #%u connect timeout after %ums", static_cast<unsigned>(reqId),
              static_cast<unsigned>(attemptConnectMs));
      return 0;
    }

    if (state->openErr != NET_OK) {
      const PDNetErr cbErr = state->openErr;
      state->connectionClosed = true;
      state->closeAtMs = millis();
      const bool canRetry = cbErr == NET_BUSY && static_cast<int32_t>(overallConnectDeadline - millis()) > 50;
      retireSocketState(pd, std::move(state), "open_cb_err", /*countFailure=*/!canRetry);
      if (canRetry) {
        evictOneIdleClient(/*preferSsl=*/useSsl, /*exclude=*/this);
        delay(25);
        reapRetiredConnectionsImpl(pd, /*forceAll=*/false);
        continue;
      }
      LOG_ERR("NET", "req #%u connect callback error: netErr=%d(%s)", static_cast<unsigned>(reqId),
              static_cast<int>(cbErr), netErrName(cbErr));
      return 0;
    }

    state_ = state.release();
    registerOpenClient(this);
    return 1;
  }
}

size_t WiFiClient::write(uint8_t b) { return write(&b, 1); }

size_t WiFiClient::write(const uint8_t* buf, size_t size) {
  if (!state_ || !state_->conn || state_->eofReached) return 0;
  if (!buf || size == 0) return 0;

  PlaydateAPI* pd = playdate_hal::pd();
  if (!pd || !pd->network || !pd->network->tcp) {
    state_->hasError = true;
    state_->eofReached = true;
    return 0;
  }

  ScopedBool ioGuard(inIo_);
  HalPowerManager::Lock powerLock;
  const uint32_t timeoutMs = std::clamp<uint32_t>(static_cast<uint32_t>(getTimeout()), 500U, 60000U);
  size_t offset = 0;
  unsigned long deadline = millis() + timeoutMs;

  while (offset < size) {
    const size_t chunk = std::min<size_t>(size - offset, kWriteChunkSize);
    const int wrote = pd->network->tcp->write(state_->conn, buf + offset, chunk);
    if (wrote > 0) {
      offset += static_cast<size_t>(wrote);
      state_->bytesWritten += static_cast<size_t>(wrote);
      const unsigned long now = millis();
      deadline = now + timeoutMs;
      if (static_cast<uint32_t>(now - state_->lastPumpMs) >= kActiveReadYieldIntervalMs) {
        state_->lastPumpMs = now;
        playdate_hal::pumpMainLoop();
      }
      continue;
    }
    if (wrote != 0 && wrote != NET_WRITE_BUSY && wrote != NET_BUSY) {
      state_->hasError = true;
      state_->eofReached = true;
      return offset;
    }
    if (state_->connectionClosed || static_cast<int32_t>(millis() - deadline) >= 0) {
      state_->hasError = true;
      state_->eofReached = true;
      return offset;
    }
    paceIdleNetworkWait(pd);
    state_->lastPumpMs = millis();
  }
  return offset;
}

void WiFiClient::pollBuffer() {
  if (!state_ || !state_->conn) return;
  if (state_->bufPos < state_->bufLen || state_->eofReached) return;

  state_->bufPos = 0;
  state_->bufLen = 0;

  PlaydateAPI* pd = playdate_hal::pd();
  if (!pd || !pd->network || !pd->network->tcp) {
    state_->hasError = true;
    state_->eofReached = true;
    return;
  }

  HalPowerManager::Lock powerLock;
  for (;;) {
    const int n = pd->network->tcp->read(state_->conn, state_->readBuf.get(), kReadChunkSize);
    if (n > 0) {
      state_->bufLen = static_cast<size_t>(n);
      state_->bytesRead += static_cast<size_t>(n);
      const unsigned long now = millis();
      if (static_cast<uint32_t>(now - state_->lastPumpMs) >= kActiveReadYieldIntervalMs) {
        state_->lastPumpMs = now;
        playdate_hal::pumpMainLoop();
      }
      return;
    }
    if (n == kPdSdk3ConnectionClosed) {
      if (state_->connectionClosed && state_->closeErr != NET_OK &&
          !isNetClosedCode(static_cast<int>(state_->closeErr))) {
        state_->hasError = true;
      }
      if (pd->network->tcp->getError) {
        const PDNetErr netErr = pd->network->tcp->getError(state_->conn);
        if (netErr != NET_OK && !isNetClosedCode(static_cast<int>(netErr)) && netErr != NET_READ_TIMEOUT &&
            netErr != NET_READ_BUSY && netErr != NET_BUSY) {
          state_->hasError = true;
        }
      }
      state_->eofReached = true;
      return;
    }
    if (n < 0 && n != NET_READ_BUSY && n != NET_BUSY && n != NET_READ_TIMEOUT && n != NET_CONNECTION_CLOSED) {
      state_->hasError = true;
      state_->eofReached = true;
      return;
    }

    if (state_->connectionClosed) {
      if (!state_->drainedAfterClose && pd->network->tcp->getBytesAvailable &&
          pd->network->tcp->getBytesAvailable(state_->conn) > 0) {
        state_->drainedAfterClose = true;
        continue;
      }
      if (state_->closeErr != NET_OK && !isNetClosedCode(static_cast<int>(state_->closeErr))) {
        state_->hasError = true;
      }
      state_->eofReached = true;
      return;
    }

    if (pd->network->tcp->getError) {
      const PDNetErr netErr = pd->network->tcp->getError(state_->conn);
      if (static_cast<int>(netErr) == kPdSdk3ConnectionClosed) {
        if (!state_->drainedAfterClose && pd->network->tcp->getBytesAvailable &&
            pd->network->tcp->getBytesAvailable(state_->conn) > 0) {
          state_->drainedAfterClose = true;
          continue;
        }
        state_->eofReached = true;
        return;
      }
      if (netErr != NET_OK && netErr != NET_READ_BUSY && netErr != NET_BUSY && netErr != NET_READ_TIMEOUT &&
          netErr != NET_CONNECTION_CLOSED) {
        state_->hasError = true;
        state_->eofReached = true;
        return;
      }
    }
    return;
  }
}

int WiFiClient::available() {
  if (!state_) return 0;
  ScopedBool ioGuard(inIo_);
  pollBuffer();
  return static_cast<int>(state_->bufLen - state_->bufPos);
}

int WiFiClient::peek() {
  if (!state_) return -1;
  ScopedBool ioGuard(inIo_);
  pollBuffer();
  if (state_->bufPos >= state_->bufLen) return -1;
  return state_->readBuf[state_->bufPos];
}

int WiFiClient::read() {
  if (!state_) return -1;
  ScopedBool ioGuard(inIo_);
  pollBuffer();
  if (state_->bufPos >= state_->bufLen) return -1;
  return state_->readBuf[state_->bufPos++];
}

int WiFiClient::read(uint8_t* buf, size_t size) {
  if (!state_ || !buf || size == 0) return 0;
  ScopedBool ioGuard(inIo_);
  pollBuffer();
  if (state_->bufPos >= state_->bufLen) {
    return state_->eofReached ? -1 : 0;
  }
  const size_t take = std::min(size, state_->bufLen - state_->bufPos);
  std::memcpy(buf, state_->readBuf.get() + state_->bufPos, take);
  state_->bufPos += take;
  return static_cast<int>(take);
}

void WiFiClient::flush() {}

void WiFiClient::stop() {
  if (!state_) return;
  unregisterOpenClient(this);
  std::unique_ptr<SocketState> owned(state_);
  state_ = nullptr;

  const bool failedBeforeResponse = owned->hasError || (owned->bytesWritten > 0 && owned->bytesRead == 0);
  const char* reason =
      owned->hasError ? "io_err" : (failedBeforeResponse ? "no_response" : (owned->eofReached ? "eof_stop" : "stop"));
  retireSocketState(playdate_hal::pd(), std::move(owned), reason, failedBeforeResponse);
}

uint8_t WiFiClient::connected() {
  if (!state_ || !state_->conn) return 0;
  ScopedBool ioGuard(inIo_);
  pollBuffer();
  return (state_->bufPos < state_->bufLen || !state_->eofReached) ? 1 : 0;
}

namespace freeink {

bool hostResolves(const char* host) { return host != nullptr && host[0] != '\0'; }

bool SecureClient::tls13Available() { return true; }

SecureClient::~SecureClient() { stop(); }

void SecureClient::setCACert(const char* rootCA) {
  _rootCA = rootCA;
  _insecure = false;
}

void SecureClient::setInsecure() { _insecure = true; }

int SecureClient::connect(IPAddress ip, uint16_t port) {
  const String host = ip.toString();
  return connect(host.c_str(), port);
}

int SecureClient::connect(const char* host, uint16_t port) {
  stop();
  _aborted = false;
  _transport.setTimeout(getTimeout());
  _transport.setConnectionTimeout(static_cast<uint32_t>(getTimeout()));
  if (!_transport.connectPlaydate(host, port, /*useSsl=*/true, _shouldAbort, _aborted)) {
    return 0;
  }
  _tcpConnected = true;
  _connected = true;
  return 1;
}

size_t SecureClient::write(uint8_t b) { return _transport.write(b); }

size_t SecureClient::write(const uint8_t* buf, size_t size) { return _transport.write(buf, size); }

int SecureClient::available() { return _transport.available(); }

int SecureClient::read() { return _transport.read(); }

int SecureClient::read(uint8_t* buf, size_t size) { return _transport.read(buf, size); }

int SecureClient::peek() { return _transport.peek(); }

void SecureClient::flush() { _transport.flush(); }

void SecureClient::stop() {
  _transport.stop();
  _tcpConnected = false;
  _connected = false;
}

uint8_t SecureClient::connected() {
  const uint8_t ok = _transport.connected();
  _connected = (ok != 0);
  return ok;
}

}  // namespace freeink

namespace playdate_hal {

HttpTelemetry getHttpTelemetry() {
  HttpTelemetry out;
  out.totalRequests = gTotalRequests;
  out.activeConnections = gActiveConnections;
  out.retiredConnections = static_cast<uint32_t>(retiredConnections().size());
  out.reapedConnections = gReapedConnections;
  out.failedRequests = gFailedRequests;
  return out;
}

void reapRetiredHttpConnections(bool forceAll) { reapRetiredConnectionsImpl(pd(), forceAll); }

void releasePendingHttpAccessContexts() {
  abandonedAccessContexts().clear();
  gGlobalNetworkAccessAllowed = false;
}

}  // namespace playdate_hal
