/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xhttp/xhttp.h"
#include "xenia/kernel/xhttp/xhttp_request.h"
#include "xenia/kernel/xnet.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

constexpr uint32_t X_XHTTP_CONNECT_FLAGS_MASK = 0x00C00003;
constexpr size_t X_XHTTP_MAX_HOST_LENGTH = 0xFF;

constexpr uint32_t X_XHTTP_MIN_REQUEST_MEMORY = 0x5D0;

constexpr uint32_t X_XHTTP_WAIT_INFINITE = 0xFFFFFFFF;

constexpr uint32_t X_XHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS = 0xFFFFFFFF;

constexpr uint32_t X_XHTTP_ACCESS_TYPE_NO_PROXY = 1;
constexpr uint32_t X_XHTTP_ACCESS_TYPE_NAMED_PROXY = 3;

static std::mutex startup_mutex_;
static std::unordered_map<uint32_t, uint32_t> startup_counts_;

template <typename T>
static object_ref<T> LookupHandle(uint32_t handle) {
  auto object =
      kernel_state()->object_table()->LookupObject<XHttpHandle>(handle);

  if (!object || object->is_stale() || object->kind() != T::kKind) {
    return nullptr;
  }

  return object_ref<T>(static_cast<T*>(object.release()));
}

static void ExecuteCompletion(KernelState* kernel_state,
                              const XHttpCompletion& completion) {
  auto* thread = XThread::GetCurrentThread();

  if (!completion.callback || !thread) {
    return;
  }

  uint32_t info_ptr = completion.info_ptr;
  uint32_t info_len = completion.info_len;
  uint32_t info_alloc = 0;

  if (!completion.info_words.empty()) {
    info_len =
        static_cast<uint32_t>(completion.info_words.size() * sizeof(uint32_t));
    info_alloc = kernel_state->memory()->SystemHeapAlloc(info_len);
    info_ptr = info_alloc;

    if (info_alloc) {
      auto* words = kernel_state->memory()->TranslateVirtual<xe::be<uint32_t>*>(
          info_alloc);
      std::copy(completion.info_words.begin(), completion.info_words.end(),
                words);
    }
  }

  uint64_t args[] = {completion.handle, completion.context, completion.status,
                     info_ptr, info_len};

  kernel_state->processor()->Execute(
      thread->thread_state(), completion.callback, args, xe::countof(args));

  if (info_alloc) {
    kernel_state->memory()->SystemHeapFree(info_alloc);
  }
}

XHttpHandle::XHttpHandle(KernelState* kernel_state, Kind kind,
                         const XHttpHandle* parent)
    : XObject(kernel_state, kObjectType), kind_(kind) {
  if (parent) {
    caller_ = parent->caller_;
    status_callback_ = parent->status_callback_;
    notification_flags_ = parent->notification_flags_;
  }
}

uint32_t XHttpHandle::SetStatusCallback(uint32_t callback,
                                        uint32_t notification_flags) {
  const uint32_t previous_callback = status_callback_;

  status_callback_ = callback;
  notification_flags_ = notification_flags;

  return previous_callback;
}

XHttpCompletion XHttpHandle::MakeCompletion(uint32_t status) const {
  XHttpCompletion completion = {};
  completion.handle = handle();
  completion.context = context_;
  completion.callback = status_callback_;
  completion.status = status;
  return completion;
}

void XHttpHandle::Close() {
  if (notification_flags_ & X_XHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
    XHttpCompletion completion =
        MakeCompletion(X_XHTTP_CALLBACK_STATUS_HANDLE_CLOSING);
    completion.info_words = {handle()};
    ExecuteCompletion(kernel_state(), completion);
  }

  ReleaseHandle();
}

XHttpSession::XHttpSession(KernelState* kernel_state, uint32_t caller,
                           std::string user_agent)
    : XHttpHandle(kernel_state, kKind, nullptr),
      user_agent_(std::move(user_agent)) {
  caller_ = caller;
}

void XHttpSession::Post(XHttpCompletion completion) {
  {
    std::lock_guard<std::mutex> lock(completions_mutex_);
    completions_.push_back(std::move(completion));
  }
  completions_event_->Set();
}

void XHttpSession::Cancel(uint32_t handle) {
  std::lock_guard<std::mutex> lock(completions_mutex_);

  std::erase_if(completions_, [handle](const XHttpCompletion& completion) {
    return completion.handle == handle;
  });
}

void XHttpSession::DoWork(uint32_t wait_ms) {
  std::unique_lock<std::mutex> lock(completions_mutex_);

  const bool infinite = wait_ms == X_XHTTP_WAIT_INFINITE;
  const auto timeout = infinite ? std::chrono::milliseconds::max()
                                : std::chrono::milliseconds(wait_ms);

  // An event, since the thread can be terminated during the wait.
  while (wait_ms && !closed_ && completions_.empty()) {
    completions_event_->Reset();

    lock.unlock();
    xe::threading::Wait(completions_event_.get(), false, timeout);
    lock.lock();

    if (!infinite) {
      break;
    }
  }

  while (!completions_.empty()) {
    const XHttpCompletion completion = std::move(completions_.front());
    completions_.pop_front();

    lock.unlock();

    if (completion.on_delivered) {
      completion.on_delivered();
    }

    ExecuteCompletion(kernel_state(), completion);
    lock.lock();
  }
}

void XHttpSession::Abort() {
  {
    std::lock_guard<std::mutex> lock(completions_mutex_);
    closed_ = true;
  }

  completions_event_->Set();
}

void XHttpSession::Close() {
  Abort();

  XHttpHandle::Close();
}

XHttpConnection::XHttpConnection(KernelState* kernel_state,
                                 XHttpSession* session, std::string host,
                                 uint16_t port, bool secure)
    : XHttpHandle(kernel_state, kKind, session),
      session_(retain_object(session)),
      host_(std::move(host)),
      port_(port),
      secure_(secure) {}

namespace xhttp {

static void InvalidateHandles(std::optional<uint32_t> caller = std::nullopt) {
  for (const auto& object :
       kernel_state()->object_table()->GetObjectsByType<XHttpHandle>()) {
    if (caller && object->caller() != *caller) {
      continue;
    }

    object->Invalidate();

    if (object->kind() == XHttpRequest::kKind) {
      static_cast<XHttpRequest*>(object.get())->Abort();
    } else if (object->kind() == XHttpSession::kKind) {
      static_cast<XHttpSession*>(object.get())->Abort();
    }
  }
}

bool Startup(uint32_t caller) {
  {
    std::lock_guard<std::mutex> lock(startup_mutex_);
    ++startup_counts_[caller];
  }

  return XThread::SetLastErrorResult(X_ERROR_SUCCESS);
}

void Shutdown(uint32_t caller) {
  {
    std::lock_guard<std::mutex> lock(startup_mutex_);
    const auto it = startup_counts_.find(caller);

    if (it == startup_counts_.end()) {
      XThread::SetLastError(XHTTP_ERROR_NOT_INITIALIZED);
      return;
    }

    if (--it->second) {
      XThread::SetLastError(X_ERROR_SUCCESS);
      return;
    }

    startup_counts_.erase(it);
  }

  InvalidateHandles(caller);
  XThread::SetLastError(X_ERROR_SUCCESS);
}

void Reset() {
  {
    std::lock_guard<std::mutex> lock(startup_mutex_);
    startup_counts_.clear();
  }

  InvalidateHandles();
}

uint32_t Open(uint32_t caller, const std::string& user_agent,
              uint32_t access_type, const std::string& proxy_name,
              bool has_proxy_bypass, uint32_t flags) {
  if (flags != X_XHTTP_FLAG_ASYNC || has_proxy_bypass ||
      (access_type > X_XHTTP_ACCESS_TYPE_NO_PROXY &&
       access_type != X_XHTTP_ACCESS_TYPE_NAMED_PROXY)) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
    return 0;
  }

  if (access_type != X_XHTTP_ACCESS_TYPE_NO_PROXY && !proxy_name.empty()) {
    XELOGW("XHTTP Open: Proxy {} is not used", proxy_name);
  }

  const auto session =
      make_object<XHttpSession>(kernel_state(), caller, user_agent);

  XThread::SetLastError(X_ERROR_SUCCESS);
  return session->handle();
}

bool CloseHandle(uint32_t handle) {
  const auto object =
      kernel_state()->object_table()->LookupObject<XHttpHandle>(handle);

  if (!object) {
    return XThread::SetLastErrorResult(X_ERROR_INVALID_HANDLE);
  }

  object->Close();

  return XThread::SetLastErrorResult(X_ERROR_SUCCESS);
}

uint32_t Connect(uint32_t session_handle, const std::string& host,
                 uint16_t port, uint32_t flags) {
  const auto session = LookupHandle<XHttpSession>(session_handle);

  if (!session) {
    XThread::SetLastError(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
    return 0;
  }

  if (host.empty() || host.size() > X_XHTTP_MAX_HOST_LENGTH ||
      (flags & ~X_XHTTP_CONNECT_FLAGS_MASK)) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
    return 0;
  }

  const bool secure = (flags & X_XHTTP_FLAG_SECURE) != 0;

  if (!port) {
    port = secure ? X_XHTTP_DEFAULT_HTTPS_PORT : X_XHTTP_DEFAULT_HTTP_PORT;
  }

  const auto connection = make_object<XHttpConnection>(
      kernel_state(), session.get(), host, port, secure);

  XELOGNETD("XHTTP Connect: {}:{}", host, port);

  XThread::SetLastError(X_ERROR_SUCCESS);
  return connection->handle();
}

uint32_t OpenRequest(uint32_t connection_handle, const std::string& verb,
                     const std::string& path, const std::string& version,
                     const std::string& referrer, uint32_t flags) {
  return OpenRequestUsingMemory(connection_handle, verb, path, version,
                                referrer, 0, 0, flags);
}

uint32_t OpenRequestUsingMemory(uint32_t connection_handle,
                                const std::string& verb,
                                const std::string& path,
                                const std::string& version,
                                const std::string& referrer,
                                uint32_t memory_ptr, uint32_t memory_size,
                                uint32_t flags) {
  const auto connection = LookupHandle<XHttpConnection>(connection_handle);

  if (!connection) {
    XThread::SetLastError(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
    return 0;
  }

  if (connection->has_request()) {
    XThread::SetLastError(X_ERROR_ALREADY_EXISTS);
    return 0;
  }

  if (path.empty()) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
    return 0;
  }

  if (path.front() != '/') {
    XThread::SetLastError(XHTTP_ERROR_UNRECOGNIZED_SCHEME);
    return 0;
  }

  if (memory_ptr ? memory_size < X_XHTTP_MIN_REQUEST_MEMORY
                 : memory_size != 0) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
    return 0;
  }

  const bool http_1_0 = xe_strcasecmp(version.c_str(), "HTTP/1.0") == 0;

  const auto request = make_object<XHttpRequest>(
      kernel_state(), connection.get(), verb.empty() ? "GET" : verb, path,
      http_1_0, referrer);

  connection->set_has_request(true);

  XELOGNET("XHTTP OpenRequest: {} {}", verb, path);

  XThread::SetLastError(X_ERROR_SUCCESS);
  return request->handle();
}

uint32_t SetStatusCallback(uint32_t handle, uint32_t callback,
                           uint32_t notification_flags) {
  const auto object =
      kernel_state()->object_table()->LookupObject<XHttpHandle>(handle);

  if (!object || object->is_stale()) {
    XThread::SetLastError(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
    return 0;
  }

  XThread::SetLastError(X_ERROR_SUCCESS);
  return object->SetStatusCallback(callback, notification_flags);
}

bool SendRequest(uint32_t request_handle, const char* headers,
                 uint32_t headers_length, const void* optional,
                 uint32_t optional_length, uint32_t total_length,
                 uint32_t context) {
  const auto request = LookupHandle<XHttpRequest>(request_handle);

  if (!request) {
    return XThread::SetLastErrorResult(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
  }

  const uint32_t result = request->Send(headers, headers_length, optional,
                                        optional_length, total_length, context);

  return XThread::SetLastErrorResult(result);
}

bool WriteData(uint32_t request_handle, const void* buffer,
               uint32_t bytes_to_write) {
  const auto request = LookupHandle<XHttpRequest>(request_handle);

  if (!request) {
    return XThread::SetLastErrorResult(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
  }

  const uint32_t result = request->Write(buffer, bytes_to_write);

  return XThread::SetLastErrorResult(result);
}

bool ReceiveResponse(uint32_t request_handle) {
  const auto request = LookupHandle<XHttpRequest>(request_handle);

  if (!request) {
    return XThread::SetLastErrorResult(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
  }

  const uint32_t result = request->Receive();

  return XThread::SetLastErrorResult(result);
}

bool QueryHeaders(uint32_t request_handle, uint32_t info_level,
                  const char* name, uint8_t* buffer,
                  xe::be<uint32_t>* buffer_length_ptr,
                  xe::be<uint32_t>* index_ptr) {
  const auto request = LookupHandle<XHttpRequest>(request_handle);

  if (!request) {
    return XThread::SetLastErrorResult(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
  }

  const uint32_t result = request->QueryHeaders(info_level, name, buffer,
                                                buffer_length_ptr, index_ptr);

  return XThread::SetLastErrorResult(result);
}

bool ReadData(uint32_t request_handle, void* buffer,
              uint32_t buffer_guest_address, uint32_t bytes_to_read) {
  const auto request = LookupHandle<XHttpRequest>(request_handle);

  if (!request) {
    return XThread::SetLastErrorResult(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
  }

  const uint32_t result =
      request->Read(buffer, buffer_guest_address, bytes_to_read);

  return XThread::SetLastErrorResult(result);
}

bool DoWork(uint32_t session_handle, uint32_t wait_ms) {
  const auto session = LookupHandle<XHttpSession>(session_handle);

  if (!session) {
    return XThread::SetLastErrorResult(XHTTP_ERROR_INCORRECT_HANDLE_TYPE);
  }

  session->DoWork(wait_ms);

  return XThread::SetLastErrorResult(X_ERROR_SUCCESS);
}

static uint32_t LookupOptionHandle(uint32_t handle, uint32_t option,
                                   object_ref<XHttpHandle>* object) {
  *object = kernel_state()->object_table()->LookupObject<XHttpHandle>(handle);

  if (!*object) {
    return X_ERROR_INVALID_HANDLE;
  }

  const bool any_handle =
      option == X_XHTTP_OPTION_CALLBACK || option == X_XHTTP_OPTION_USER_VALUE;

  if ((*object)->is_stale() ||
      (!any_handle && (*object)->kind() != XHttpRequest::kKind)) {
    return XHTTP_ERROR_INCORRECT_HANDLE_TYPE;
  }

  return X_ERROR_SUCCESS;
}

bool SetOption(uint32_t handle, uint32_t option, const void* buffer,
               uint32_t buffer_length) {
  switch (option) {
    case X_XHTTP_OPTION_CALLBACK:
    case X_XHTTP_OPTION_RECEIVE_TIMEOUT:
    case X_XHTTP_OPTION_DISABLE_FEATURE:
    case X_XHTTP_OPTION_REDIRECT_POLICY:
    case X_XHTTP_OPTION_MAX_REDIRECTS:
    case X_XHTTP_OPTION_MAX_STATUS_CONTINUE:
    case X_XHTTP_OPTION_USER_VALUE:
      break;
    case X_XHTTP_OPTION_READ_BUFFER_SIZE:
    case X_XHTTP_OPTION_SECURITY_FEATURE:
    case 104:
    case 105:
    case 108:
    case 110:
    case 113:
    case 114:
    case 115:
      XELOGNETD("XHTTP SetOption: Option {} has no effect", option);
      return XThread::SetLastErrorResult(X_ERROR_SUCCESS);
    case X_XHTTP_OPTION_CONNECTION_DEST_ADDRESS:
      return XThread::SetLastErrorResult(XHTTP_ERROR_OPTION_NOT_SETTABLE);
    default:
      XELOGNETD("XHTTP SetOption: Unknown option {}", option);
      return XThread::SetLastErrorResult(XHTTP_ERROR_INVALID_OPTION);
  }

  object_ref<XHttpHandle> object;
  const uint32_t error = LookupOptionHandle(handle, option, &object);

  if (error) {
    return XThread::SetLastErrorResult(error);
  }

  if (!buffer || buffer_length != sizeof(uint32_t)) {
    return XThread::SetLastErrorResult(X_ERROR_INVALID_PARAMETER);
  }

  const uint32_t value = xe::load_and_swap<uint32_t>(buffer);

  if (option == X_XHTTP_OPTION_CALLBACK) {
    object->SetStatusCallback(value, X_XHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS);
    return XThread::SetLastErrorResult(X_ERROR_SUCCESS);
  }

  if (option == X_XHTTP_OPTION_USER_VALUE) {
    object->set_user_value(value);
    return XThread::SetLastErrorResult(X_ERROR_SUCCESS);
  }

  const uint32_t result =
      static_cast<XHttpRequest*>(object.get())->SetOption(option, value);

  return XThread::SetLastErrorResult(result);
}

bool QueryOption(uint32_t handle, uint32_t option, void* buffer,
                 xe::be<uint32_t>* buffer_length) {
  if (!buffer_length || (*buffer_length && !buffer)) {
    return XThread::SetLastErrorResult(X_ERROR_INVALID_PARAMETER);
  }

  switch (option) {
    case X_XHTTP_OPTION_CALLBACK:
    case X_XHTTP_OPTION_RECEIVE_TIMEOUT:
    case X_XHTTP_OPTION_KEEP_CONNECTION:
    case X_XHTTP_OPTION_DISABLE_FEATURE:
    case X_XHTTP_OPTION_REDIRECT_POLICY:
    case X_XHTTP_OPTION_MAX_REDIRECTS:
    case X_XHTTP_OPTION_MAX_STATUS_CONTINUE:
    case X_XHTTP_OPTION_USER_VALUE:
      break;
    default:
      XELOGNETD("XHTTP QueryOption: Unsupported option {}", option);
      return XThread::SetLastErrorResult(XHTTP_ERROR_INVALID_OPTION);
  }

  object_ref<XHttpHandle> object;
  uint32_t error = LookupOptionHandle(handle, option, &object);

  if (error) {
    return XThread::SetLastErrorResult(error);
  }

  uint32_t value = 0;

  if (option == X_XHTTP_OPTION_CALLBACK) {
    value = object->status_callback();
  } else if (option == X_XHTTP_OPTION_USER_VALUE) {
    value = object->user_value();
  } else {
    error =
        static_cast<XHttpRequest*>(object.get())->QueryOption(option, &value);
  }

  if (error) {
    return XThread::SetLastErrorResult(error);
  }

  const bool fits = *buffer_length >= sizeof(uint32_t);
  *buffer_length = sizeof(uint32_t);

  if (!fits) {
    return XThread::SetLastErrorResult(X_ERROR_INSUFFICIENT_BUFFER);
  }

  xe::store_and_swap<uint32_t>(buffer, value);

  return XThread::SetLastErrorResult(X_ERROR_SUCCESS);
}

}  // namespace xhttp

}  // namespace kernel
}  // namespace xe
