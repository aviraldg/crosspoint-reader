#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include "Client.h"

namespace playdate_net {
struct SocketState;
}

class WiFiClient : public Client {
 public:
  using AbortCallback = std::function<bool()>;

  WiFiClient() = default;
  ~WiFiClient() override;

  WiFiClient(const WiFiClient&) = delete;
  WiFiClient& operator=(const WiFiClient&) = delete;

  void setConnectionTimeout(uint32_t timeoutMs) { connectTimeoutMs_ = timeoutMs; }
  uint32_t getConnectionTimeout() const { return connectTimeoutMs_; }

  int connect(IPAddress ip, uint16_t port) override;
  int connect(const char* host, uint16_t port) override;
  int connectPlaydate(const char* host, uint16_t port, bool useSsl, const AbortCallback& shouldAbort, bool& abortedOut);

  size_t write(uint8_t b) override;
  size_t write(const uint8_t* buf, size_t size) override;
  int available() override;
  int read() override;
  int read(uint8_t* buf, size_t size) override;
  int peek() override;
  void flush() override;
  void stop() override;
  uint8_t connected() override;
  operator bool() override { return connected() != 0; }

  bool isSsl() const;
  bool isIdle() const { return state_ != nullptr && !inIo_; }

 private:
  void pollBuffer();

  playdate_net::SocketState* state_ = nullptr;
  uint32_t connectTimeoutMs_ = 15000;
  bool inIo_ = false;
};
