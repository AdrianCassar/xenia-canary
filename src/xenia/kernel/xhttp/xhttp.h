/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XHTTP_XHTTP_H_
#define XENIA_KERNEL_XHTTP_XHTTP_H_

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "xenia/base/threading.h"
#include "xenia/kernel/xnet.h"
#include "xenia/kernel/xobject.h"

namespace xe {
namespace kernel {

constexpr uint16_t X_XHTTP_DEFAULT_HTTP_PORT = 80;
constexpr uint16_t X_XHTTP_DEFAULT_HTTPS_PORT = 443;

constexpr uint32_t X_XHTTP_FLAG_ASYNC = 0x10000000;
constexpr uint32_t X_XHTTP_FLAG_SECURE = 0x00800000;

constexpr uint32_t X_XHTTP_CALLBACK_STATUS_HANDLE_CLOSING = 0x00000800;
constexpr uint32_t X_XHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE = 0x00020000;
constexpr uint32_t X_XHTTP_CALLBACK_STATUS_READ_COMPLETE = 0x00080000;
constexpr uint32_t X_XHTTP_CALLBACK_STATUS_WRITE_COMPLETE = 0x00100000;
constexpr uint32_t X_XHTTP_CALLBACK_STATUS_REQUEST_ERROR = 0x00200000;
constexpr uint32_t X_XHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE = 0x00400000;

constexpr uint32_t X_XHTTP_API_RECEIVE_RESPONSE = 1;
constexpr uint32_t X_XHTTP_API_READ_DATA = 3;
constexpr uint32_t X_XHTTP_API_SEND_REQUEST = 5;

constexpr uint32_t X_XHTTP_OPTION_CALLBACK = 1;
constexpr uint32_t X_XHTTP_OPTION_RECEIVE_TIMEOUT = 6;
constexpr uint32_t X_XHTTP_OPTION_READ_BUFFER_SIZE = 12;
constexpr uint32_t X_XHTTP_OPTION_KEEP_CONNECTION = 22;
constexpr uint32_t X_XHTTP_OPTION_DISABLE_FEATURE = 63;
constexpr uint32_t X_XHTTP_OPTION_REDIRECT_POLICY = 88;
constexpr uint32_t X_XHTTP_OPTION_MAX_REDIRECTS = 89;
constexpr uint32_t X_XHTTP_OPTION_MAX_STATUS_CONTINUE = 90;
constexpr uint32_t X_XHTTP_OPTION_CONNECTION_DEST_ADDRESS = 100;
constexpr uint32_t X_XHTTP_OPTION_SECURITY_FEATURE = 101;
constexpr uint32_t X_XHTTP_OPTION_USER_VALUE = 103;

constexpr uint32_t X_XHTTP_OPTION_REDIRECT_POLICY_NEVER = 0;
constexpr uint32_t X_XHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP = 1;
constexpr uint32_t X_XHTTP_OPTION_REDIRECT_POLICY_ALWAYS = 2;
constexpr uint32_t X_XHTTP_OPTION_REDIRECT_POLICY_NO_SCHEME_CHANGES = 3;

struct XHTTP_URL_COMPONENTS {
  xe::be<uint32_t> struct_size;
  xe::be<uint32_t> scheme_ptr;
  xe::be<uint32_t> scheme_length;
  xe::be<uint32_t> scheme;
  xe::be<uint32_t> host_name_ptr;
  xe::be<uint32_t> host_name_length;
  xe::be<uint16_t> port;
  xe::be<uint32_t> user_name_ptr;
  xe::be<uint32_t> user_name_length;
  xe::be<uint32_t> password_ptr;
  xe::be<uint32_t> password_length;
  xe::be<uint32_t> url_path_ptr;
  xe::be<uint32_t> url_path_length;
  xe::be<uint32_t> extra_info_ptr;
  xe::be<uint32_t> extra_info_length;
};
static_assert_size(XHTTP_URL_COMPONENTS, 0x3C);

struct XHttpCompletion {
  uint32_t handle = 0;
  uint32_t context = 0;
  uint32_t callback = 0;
  uint32_t status = 0;
  uint32_t info_ptr = 0;
  uint32_t info_len = 0;
  std::vector<uint32_t> info_words;
  std::function<void()> on_delivered;
};

class XHttpHandle : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Http;

  enum class Kind {
    kRequest = 1,
    kConnection = 2,
    kSession = 3,
  };

  Kind kind() const { return kind_; }
  uint32_t caller() const { return caller_; }
  uint32_t status_callback() const { return status_callback_; }

  uint32_t user_value() const { return user_value_; }
  void set_user_value(uint32_t value) { user_value_ = value; }

  bool is_stale() const { return stale_; }
  void Invalidate() { stale_ = true; }

  uint32_t SetStatusCallback(uint32_t callback, uint32_t notification_flags);

  virtual void Close();

 protected:
  XHttpHandle(KernelState* kernel_state, Kind kind, const XHttpHandle* parent);

  XHttpCompletion MakeCompletion(uint32_t status) const;

  uint32_t status_callback_ = 0;
  uint32_t notification_flags_ = 0;
  uint32_t context_ = 0;
  uint32_t caller_ = 0;

 private:
  Kind kind_;
  uint32_t user_value_ = 0;
  std::atomic<bool> stale_ = false;
};

class XHttpSession : public XHttpHandle {
 public:
  static constexpr Kind kKind = Kind::kSession;

  XHttpSession(KernelState* kernel_state, uint32_t caller,
               std::string user_agent);

  const std::string& user_agent() const { return user_agent_; }

  void Post(XHttpCompletion completion);
  void Cancel(uint32_t handle);
  void DoWork(uint32_t wait_ms);

  void Close() override;
  void Abort();

 private:
  std::string user_agent_;

  std::mutex completions_mutex_;
  std::unique_ptr<xe::threading::Event> completions_event_ =
      xe::threading::Event::CreateManualResetEvent(false);
  std::deque<XHttpCompletion> completions_;
  bool closed_ = false;
};

class XHttpConnection : public XHttpHandle {
 public:
  static constexpr Kind kKind = Kind::kConnection;

  XHttpConnection(KernelState* kernel_state, XHttpSession* session,
                  std::string host, uint16_t port, bool secure);

  XHttpSession* session() const { return session_.get(); }
  const std::string& host() const { return host_; }
  uint16_t port() const { return port_; }
  bool secure() const { return secure_; }

  bool has_request() const { return has_request_; }
  void set_has_request(bool has_request) { has_request_ = has_request; }

 private:
  object_ref<XHttpSession> session_;
  std::string host_;
  uint16_t port_;
  bool secure_;
  bool has_request_ = false;
};

namespace xhttp {

bool Startup(uint32_t caller);

void Shutdown(uint32_t caller);

void Reset();

uint32_t Open(uint32_t caller, const std::string& user_agent,
              uint32_t access_type, const std::string& proxy_name,
              bool has_proxy_bypass, uint32_t flags);

bool CloseHandle(uint32_t handle);

uint32_t Connect(uint32_t session_handle, const std::string& host,
                 uint16_t port, uint32_t flags);

uint32_t OpenRequest(uint32_t connection_handle, const std::string& verb,
                     const std::string& path, const std::string& version,
                     const std::string& referrer, uint32_t flags);

uint32_t OpenRequestUsingMemory(uint32_t connection_handle,
                                const std::string& verb,
                                const std::string& path,
                                const std::string& version,
                                const std::string& referrer,
                                uint32_t memory_ptr, uint32_t memory_size,
                                uint32_t flags);

uint32_t SetStatusCallback(uint32_t handle, uint32_t callback,
                           uint32_t notification_flags);

bool SendRequest(uint32_t request_handle, const char* headers,
                 uint32_t headers_length, const void* optional,
                 uint32_t optional_length, uint32_t total_length,
                 uint32_t context);

bool WriteData(uint32_t request_handle, const void* buffer,
               uint32_t bytes_to_write);

bool ReceiveResponse(uint32_t request_handle);

bool QueryHeaders(uint32_t request_handle, uint32_t info_level,
                  const char* name, uint8_t* buffer,
                  xe::be<uint32_t>* buffer_length_ptr,
                  xe::be<uint32_t>* index_ptr);

bool ReadData(uint32_t request_handle, void* buffer,
              uint32_t buffer_guest_address, uint32_t bytes_to_read);

bool CrackUrl(const std::string& url, uint32_t url_guest_address,
              uint32_t url_length, uint32_t flags,
              XHTTP_URL_COMPONENTS* components);

bool CrackUrlW(const std::u16string& url, uint32_t url_guest_address,
               uint32_t url_length, uint32_t flags,
               XHTTP_URL_COMPONENTS* components);

bool DoWork(uint32_t session_handle, uint32_t wait_ms);

bool SetOption(uint32_t handle, uint32_t option, const void* buffer,
               uint32_t buffer_length);

bool QueryOption(uint32_t handle, uint32_t option, void* buffer,
                 xe::be<uint32_t>* buffer_length);

}  // namespace xhttp

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XHTTP_XHTTP_H_
