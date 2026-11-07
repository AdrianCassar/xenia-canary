/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XHTTP_XHTTP_REQUEST_H_
#define XENIA_KERNEL_XHTTP_XHTTP_REQUEST_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/kernel/xhttp/xhttp.h"

struct curl_slist;

namespace xe {
namespace kernel {

class XHttpRequest : public XHttpHandle {
 public:
  static constexpr Kind kKind = Kind::kRequest;

  XHttpRequest(KernelState* kernel_state, XHttpConnection* connection,
               std::string verb, std::string path, bool http_1_0,
               std::string referrer);

  void Close() override;
  void Abort();

  uint32_t Send(const char* headers, uint32_t headers_length,
                const void* optional, uint32_t optional_length,
                uint32_t total_length, uint32_t context);
  uint32_t Write(const void* buffer, uint32_t bytes_to_write);
  uint32_t Receive();
  uint32_t QueryHeaders(uint32_t info_level, const char* name, uint8_t* buffer,
                        xe::be<uint32_t>* buffer_length_ptr,
                        xe::be<uint32_t>* index_ptr);
  uint32_t Read(void* buffer, uint32_t buffer_guest_address,
                uint32_t bytes_to_read);

  uint32_t SetOption(uint32_t option, uint32_t value);
  uint32_t QueryOption(uint32_t option, uint32_t* value) const;

  void OnConnected();
  void OnHeader(std::string_view line);
  void OnBody(std::string_view data);
  size_t ReadBody(char* buffer, size_t size);
  bool SeekBody(uint64_t offset);
  bool ShouldAbort(uint64_t downloaded, uint64_t uploaded);

 private:
  enum class State {
    kOpened,
    kSending,
    kSent,
    kReceiving,
    kHeadersReceived,
  };

  void ResetTransfer();
  void Run();
  void StartWorker();
  bool WaitForBody(std::unique_lock<std::mutex>& lock,
                   const std::function<bool()>& ready);
  bool HasTimedOut() const;
  uint32_t AppendBody(const void* buffer, uint32_t length);
  uint32_t AppendChunkedBody(const void* buffer, uint32_t length);
  uint32_t Perform();
  void SetHeadersReady();
  void PostResponse();
  void CompleteRead();
  std::string TakeBody(uint32_t length);
  bool HasRequestHeader(const char* name) const;
  curl_slist* BuildCurlHeaders(bool same_host) const;
  void Post(uint32_t status, uint32_t info_ptr, uint32_t info_len,
            std::vector<uint32_t> info_words,
            std::function<void()> on_delivered = nullptr);

  object_ref<XHttpConnection> connection_;
  std::string verb_;
  std::string path_;
  bool http_1_0_;
  std::string referrer_;
  std::vector<std::string> request_headers_;

  uint32_t redirect_policy_ = X_XHTTP_OPTION_REDIRECT_POLICY_NO_SCHEME_CHANGES;
  uint32_t max_redirects_ = 0;
  std::atomic<uint32_t> receive_timeout_ms_ = 180000;

  uint32_t disabled_features_ = 0;
  uint32_t max_status_continue_ = 10;

  std::atomic<State> state_ = State::kOpened;

  std::mutex close_mutex_;
  std::atomic<bool> closed_ = false;

  std::mutex body_mutex_;
  std::condition_variable body_cv_;
  std::string request_body_;
  size_t body_offset_ = 0;
  uint32_t total_length_ = 0;
  std::atomic<bool> write_pending_ = false;

  bool chunked_ = false;
  bool chunked_complete_ = false;
  std::string chunked_raw_;

  std::atomic<std::chrono::steady_clock::time_point> wait_start_;
  std::chrono::steady_clock::time_point last_progress_;
  uint64_t last_downloaded_ = 0;
  uint64_t last_uploaded_ = 0;
  bool timed_out_ = false;

  std::mutex response_mutex_;
  bool transfer_active_ = false;
  std::atomic<bool> transfer_cancelled_ = false;
  bool connected_ = false;
  bool transfer_connected_ = false;
  bool can_redirect_ = false;
  bool headers_ready_ = false;
  bool response_done_ = false;
  uint32_t response_error_ = 0;

  uint32_t status_code_ = 0;
  std::string response_headers_;
  std::string response_body_;
  size_t read_offset_ = 0;

  bool read_pending_ = false;
  void* read_buffer_ = nullptr;
  uint32_t read_buffer_address_ = 0;
  uint32_t read_length_ = 0;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XHTTP_XHTTP_REQUEST_H_
