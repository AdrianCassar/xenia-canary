/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/curl_utils.h"
#include "xenia/kernel/xhttp/xhttp_headers.h"
#include "xenia/kernel/xhttp/xhttp_request.h"
#include "xenia/kernel/xnet.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

constexpr long kConnectTimeoutSeconds = 60;
constexpr long kReceiveTimeoutSeconds = 180;
constexpr uint32_t kDefaultMaxRedirects = 10;

enum class ChunkedResult { kComplete, kIncomplete, kInvalid };

static size_t AppendToString(void* data, size_t size, size_t nmemb,
                             void* clientp) {
  const size_t realsize = size * nmemb;
  static_cast<std::string*>(clientp)->append(static_cast<char*>(data),
                                             realsize);
  return realsize;
}

struct ResponseBuffers {
  std::string* headers;
  std::string* body;
};

static size_t AppendResponseHeader(void* data, size_t size, size_t nmemb,
                                   void* clientp) {
  const size_t realsize = size * nmemb;
  const auto* response = static_cast<ResponseBuffers*>(clientp);

  if (std::string_view(static_cast<char*>(data), realsize)
          .starts_with("HTTP/")) {
    response->headers->clear();
    response->body->clear();
  }

  response->headers->append(static_cast<char*>(data), realsize);
  return realsize;
}

static uint32_t CurlErrorToXHttp(CURLcode result) {
  switch (result) {
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_RESOLVE_HOST:
      return XHTTP_ERROR_NAME_NOT_RESOLVED;
    case CURLE_OPERATION_TIMEDOUT:
      return XHTTP_ERROR_TIMEOUT;
    case CURLE_UNSUPPORTED_PROTOCOL:
      return XHTTP_ERROR_REDIRECT_FAILED;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_SSL_CACERT_BADFILE:
      return XHTTP_ERROR_SECURE_FAILURE;
    case CURLE_WEIRD_SERVER_REPLY:
    case CURLE_BAD_CONTENT_ENCODING:
      return XHTTP_ERROR_INVALID_SERVER_RESPONSE;
    default:
      return XHTTP_ERROR_CONNECTION_ERROR;
  }
}

static void SetCurlMethod(CURL* curl_handle, const std::string& verb,
                          uint32_t body_length) {
  if (verb == "GET") {
    curl_easy_setopt(curl_handle, CURLOPT_HTTPGET, 1L);
    return;
  }

  if (verb == "HEAD") {
    curl_easy_setopt(curl_handle, CURLOPT_NOBODY, 1L);
    return;
  }

  if (verb != "POST") {
    curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, verb.c_str());
  }

  // An empty POST still goes out with Content-Length: 0.
  if (verb == "POST" || body_length) {
    curl_easy_setopt(curl_handle, CURLOPT_POST, 1L);
    curl_easy_setopt(curl_handle, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(body_length));
  }
}

static int OnCurlConnected(void* clientp, char* conn_primary_ip,
                           char* conn_local_ip, int conn_primary_port,
                           int conn_local_port) {
  static_cast<XHttpRequest*>(clientp)->OnConnected();
  return CURL_PREREQFUNC_OK;
}

static size_t ReadRequestBody(char* buffer, size_t size, size_t nitems,
                              void* userdata) {
  return static_cast<XHttpRequest*>(userdata)->ReadBody(buffer, size * nitems);
}

static int SeekRequestBody(void* userdata, curl_off_t offset, int origin) {
  if (origin != SEEK_SET || offset < 0) {
    return CURL_SEEKFUNC_CANTSEEK;
  }

  return static_cast<XHttpRequest*>(userdata)->SeekBody(
             static_cast<uint64_t>(offset))
             ? CURL_SEEKFUNC_OK
             : CURL_SEEKFUNC_FAIL;
}

static int AbortIfClosed(void* clientp, curl_off_t dltotal, curl_off_t dlnow,
                         curl_off_t ultotal, curl_off_t ulnow) {
  return static_cast<XHttpRequest*>(clientp)->closed() ? 1 : 0;
}

static std::string RedirectProtocols(uint32_t policy,
                                     const std::string& scheme) {
  switch (policy) {
    case X_XHTTP_OPTION_REDIRECT_POLICY_ALWAYS:
      return "http,https";
    case X_XHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP:
      return scheme == "https" ? "https" : "http,https";
    default:
      return scheme;
  }
}

static std::string ResolveRedirectHost(KernelState* kernel_state,
                                       const std::string& host) {
  const std::string redirect =
      kernel_state->GetXboxLiveAPI()->GetHostRedirect(host);

  return redirect.empty() ? host : redirect;
}

// Decodes a body framed with chunked transfer encoding.
static ChunkedResult DecodeChunked(std::string_view raw, std::string& out) {
  constexpr std::string_view kCrlf = "\r\n";

  out.clear();

  while (true) {
    const size_t line_end = raw.find(kCrlf);

    if (line_end == std::string_view::npos) {
      return ChunkedResult::kIncomplete;
    }

    // Chunk size in hex, optionally followed by ";extensions".
    const std::string_view size_line = raw.substr(0, line_end);
    const std::string size_field = xe::string_util::trim(
        std::string(size_line.substr(0, size_line.find(';'))));

    uint32_t size = 0;
    const char* size_end = size_field.data() + size_field.size();
    const auto [parsed_end, error] =
        std::from_chars(size_field.data(), size_end, size, 16);
    if (error != std::errc() || parsed_end != size_end) {
      return ChunkedResult::kInvalid;
    }

    raw.remove_prefix(line_end + kCrlf.size());

    // Last chunk. Any trailers that follow are dropped.
    if (!size) {
      return ChunkedResult::kComplete;
    }

    if (raw.size() < size + kCrlf.size()) {
      return ChunkedResult::kIncomplete;
    }

    if (raw.substr(size, kCrlf.size()) != kCrlf) {
      return ChunkedResult::kInvalid;
    }

    out.append(raw.substr(0, size));
    raw.remove_prefix(size + kCrlf.size());
  }
}

static bool IsChunkedTransferHeader(const std::string& header) {
  return IsHeaderNamed(header, "Transfer-Encoding") &&
         xe::utf8::lower_ascii(header).find("chunked") != std::string::npos;
}

XHttpRequest::XHttpRequest(KernelState* kernel_state,
                           XHttpConnection* connection, std::string verb,
                           std::string path, bool http_1_0,
                           std::string referrer)
    : XHttpHandle(kernel_state, kKind, connection),
      connection_(retain_object(connection)),
      verb_(std::move(verb)),
      path_(std::move(path)),
      http_1_0_(http_1_0),
      referrer_(std::move(referrer)) {}

void XHttpRequest::Abort() {
  {
    std::lock_guard<std::mutex> lock(close_mutex_);
    closed_ = true;
  }

  {
    std::lock_guard<std::mutex> lock(body_mutex_);
  }

  body_cv_.notify_all();
}

void XHttpRequest::Close() {
  Abort();

  connection_->session()->Cancel(handle());
  connection_->set_has_request(false);

  XHttpHandle::Close();
}

void XHttpRequest::Post(uint32_t status, uint32_t info_ptr, uint32_t info_len,
                        std::vector<uint32_t> info_words,
                        std::function<void()> on_delivered) {
  std::lock_guard<std::mutex> lock(close_mutex_);

  if (closed_) {
    return;
  }

  XHttpCompletion completion = MakeCompletion(status);
  if (!(notification_flags_ & status)) {
    completion.callback = 0;
  }
  completion.info_ptr = info_ptr;
  completion.info_len = info_len;
  completion.info_words = std::move(info_words);
  completion.on_delivered = std::move(on_delivered);

  connection_->session()->Post(std::move(completion));
}

bool XHttpRequest::HasRequestHeader(const char* name) const {
  return std::any_of(request_headers_.begin(), request_headers_.end(),
                     [name](const std::string& header) {
                       return IsHeaderNamed(header, name);
                     });
}

curl_slist* XHttpRequest::BuildCurlHeaders() const {
  curl_slist* headers = nullptr;
  for (const auto& header : request_headers_) {
    headers = curl_slist_append(headers, header.c_str());
  }

  if (!referrer_.empty() && !HasRequestHeader("Referer")) {
    headers = curl_slist_append(headers, ("Referer: " + referrer_).c_str());
  }

  for (const char* name : {"Accept", "Expect", "Content-Type"}) {
    if (!HasRequestHeader(name)) {
      headers = curl_slist_append(headers, fmt::format("{}:", name).c_str());
    }
  }

  return headers;
}

uint32_t XHttpRequest::Perform() {
  const std::string& host = connection_->host();
  const uint16_t port = connection_->port();

  const std::string target = ResolveRedirectHost(kernel_state(), host);

  const bool target_is_url = target.find("://") != std::string::npos;

  const bool secure = connection_->secure() && target == host;

  const std::string url =
      target_is_url ? target + path_
                    : fmt::format("{}://{}:{}{}", secure ? "https" : "http",
                                  host, port, path_);
  const std::string scheme =
      xe::utf8::lower_ascii(url.substr(0, url.find("://")));

  CURL* curl_handle = curl_easy_init();
  if (!curl_handle) {
    XELOGE("XHttp: Cannot initialize CURL");
    return XHTTP_ERROR_INTERNAL_ERROR;
  }

  char error_buffer[CURL_ERROR_SIZE] = {};

  util::SetCurlCABundle(curl_handle);
  curl_easy_setopt(curl_handle, CURLOPT_ERRORBUFFER, error_buffer);
  curl_easy_setopt(curl_handle, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl_handle, CURLOPT_USERAGENT,
                   connection_->session()->user_agent().c_str());
  curl_easy_setopt(curl_handle, CURLOPT_HTTP_VERSION,
                   http_1_0_ ? CURL_HTTP_VERSION_1_0 : CURL_HTTP_VERSION_1_1);

  SetCurlMethod(curl_handle, verb_, total_length_);
  curl_easy_setopt(curl_handle, CURLOPT_READFUNCTION, ReadRequestBody);
  curl_easy_setopt(curl_handle, CURLOPT_READDATA, this);
  curl_easy_setopt(curl_handle, CURLOPT_SEEKFUNCTION, SeekRequestBody);
  curl_easy_setopt(curl_handle, CURLOPT_SEEKDATA, this);

  curl_easy_setopt(curl_handle, CURLOPT_PREREQFUNCTION, OnCurlConnected);
  curl_easy_setopt(curl_handle, CURLOPT_PREREQDATA, this);

  curl_easy_setopt(curl_handle, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl_handle, CURLOPT_XFERINFOFUNCTION, AbortIfClosed);
  curl_easy_setopt(curl_handle, CURLOPT_XFERINFODATA, this);

  if (max_redirects_) {
    const std::string protocols = RedirectProtocols(redirect_policy_, scheme);

    curl_easy_setopt(curl_handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl_handle, CURLOPT_MAXREDIRS,
                     static_cast<long>(max_redirects_));
    curl_easy_setopt(curl_handle, CURLOPT_REDIR_PROTOCOLS_STR,
                     protocols.c_str());
  }

  curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
  curl_easy_setopt(curl_handle, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(curl_handle, CURLOPT_LOW_SPEED_TIME, kReceiveTimeoutSeconds);

  curl_slist* connect_to = nullptr;
  if (target != host && !target_is_url) {
    std::string connect_to_port;
    if (target.find(':') == std::string::npos) {
      connect_to_port = connection_->secure()
                            ? fmt::format(":{}", X_XHTTP_DEFAULT_HTTP_PORT)
                            : ":";
    }

    const std::string connect_to_entry = host + "::" + target + connect_to_port;

    connect_to = curl_slist_append(nullptr, connect_to_entry.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_CONNECT_TO, connect_to);
  }

  curl_slist* headers = BuildCurlHeaders();
  curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);

  curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, AppendToString);
  curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, &response_body_);
  ResponseBuffers response = {&response_headers_, &response_body_};
  curl_easy_setopt(curl_handle, CURLOPT_HEADERFUNCTION, AppendResponseHeader);
  curl_easy_setopt(curl_handle, CURLOPT_HEADERDATA, &response);

  XELOGNETD("XHttp: {} {} (connecting to: {})", verb_, url, target);

  const CURLcode result = curl_easy_perform(curl_handle);
  uint32_t error = X_ERROR_SUCCESS;

  if (result == CURLE_OK || result == CURLE_TOO_MANY_REDIRECTS) {
    long response_code = 0;
    curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &response_code);
    status_code_ = static_cast<uint32_t>(response_code);

    XELOGI("XHttp: {} {} -> status {} ({} body bytes)", verb_, path_,
           status_code_, response_body_.size());
  } else {
    error = CurlErrorToXHttp(result);

    XELOGE("XHttp: {} {} (connecting to: {}) failed, CURL error {}: {}", verb_,
           url, target, static_cast<uint32_t>(result),
           error_buffer[0] ? error_buffer : curl_easy_strerror(result));
  }

  curl_slist_free_all(headers);
  curl_slist_free_all(connect_to);
  curl_easy_cleanup(curl_handle);

  return error;
}

uint32_t XHttpRequest::Send(const char* headers, uint32_t headers_length,
                            const void* optional, uint32_t optional_length,
                            uint32_t total_length, uint32_t context) {
  if (state_ != State::kOpened) {
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  if (!total_length && (optional || optional_length)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (headers) {
    const std::string raw_headers = headers_length == static_cast<uint32_t>(-1)
                                        ? std::string(headers)
                                        : std::string(headers, headers_length);

    for (const auto& header : SplitHeaderLines(raw_headers)) {
      request_headers_.emplace_back(header);
    }
  }

  {
    std::lock_guard<std::mutex> lock(body_mutex_);

    if (optional && optional_length) {
      request_body_.append(static_cast<const char*>(optional), optional_length);
    }

    total_length_ = total_length;
  }

  context_ = context;
  state_ = State::kSending;

  // Chunked body: buffer it and send with a Content-Length once the last
  // chunk is written.
  if (!total_length &&
      std::erase_if(request_headers_, IsChunkedTransferHeader)) {
    chunked_ = true;

    XELOGNETD("XHttp: {} {} uses a chunked body, waiting for the last chunk",
              verb_, path_);

    OnConnected();

    return X_ERROR_SUCCESS;
  }

  StartWorker();

  return X_ERROR_SUCCESS;
}

void XHttpRequest::StartWorker() {
  auto thread = object_ref<XThread>(new XHostThread(
      kernel_state(), 128 * 1024, 0,
      [request = retain_object(this)]() -> int {
        request->Run();
        return 0;
      },
      kernel_state()->GetSystemProcess()));
  thread->set_name("XHTTP Async Worker");
  thread->Create();
}

void XHttpRequest::Run() {
  const uint32_t error = Perform();

  std::lock_guard<std::mutex> lock(response_mutex_);

  if (!connected_) {
    Post(X_XHTTP_CALLBACK_STATUS_REQUEST_ERROR, 0, 0,
         {X_XHTTP_API_SEND_REQUEST,
          error ? error : XHTTP_ERROR_CONNECTION_ERROR});
    return;
  }

  response_done_ = true;
  response_error_ = error;

  if (receive_called_) {
    PostResponse();
  }
}

void XHttpRequest::OnConnected() {
  std::lock_guard<std::mutex> lock(response_mutex_);

  if (connected_) {
    return;
  }

  connected_ = true;

  Post(X_XHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, 0, 0, {},
       [request = retain_object(this)]() { request->state_ = State::kSent; });
}

void XHttpRequest::PostResponse() {
  if (response_error_) {
    Post(X_XHTTP_CALLBACK_STATUS_REQUEST_ERROR, 0, 0,
         {X_XHTTP_API_RECEIVE_RESPONSE, response_error_});
    return;
  }

  Post(X_XHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, 0, 0, {},
       [request = retain_object(this)]() {
         request->state_ = State::kHeadersReceived;
       });
}

size_t XHttpRequest::ReadBody(char* buffer, size_t size) {
  std::unique_lock<std::mutex> lock(body_mutex_);

  body_cv_.wait(lock, [this]() {
    return closed_ || body_offset_ < request_body_.size() ||
           request_body_.size() >= total_length_;
  });

  if (closed_) {
    return CURL_READFUNC_ABORT;
  }

  // Curl was told the total length, so nothing past it.
  const size_t body_size =
      std::min<size_t>(request_body_.size(), total_length_);
  const size_t to_copy =
      body_offset_ < body_size ? std::min(size, body_size - body_offset_) : 0;
  std::memcpy(buffer, request_body_.data() + body_offset_, to_copy);
  body_offset_ += to_copy;

  return to_copy;
}

bool XHttpRequest::SeekBody(uint64_t offset) {
  std::lock_guard<std::mutex> lock(body_mutex_);

  if (offset > request_body_.size()) {
    return false;
  }

  body_offset_ = static_cast<size_t>(offset);
  return true;
}

uint32_t XHttpRequest::Write(const void* buffer, uint32_t bytes_to_write) {
  // Curl is still waiting on ReadBody, so keep accepting the remaining bytes.
  const State state = state_;
  if ((state != State::kSent && state != State::kReceiving) || write_pending_) {
    XELOGNETD("XHttp: WriteData rejected (state {}, write pending {})",
              static_cast<int>(state), write_pending_.load());
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  const uint32_t result = chunked_ ? AppendChunkedBody(buffer, bytes_to_write)
                                   : AppendBody(buffer, bytes_to_write);
  if (result != X_ERROR_SUCCESS) {
    return result;
  }

  write_pending_ = true;

  Post(X_XHTTP_CALLBACK_STATUS_WRITE_COMPLETE, 0, 0, {bytes_to_write},
       [request = retain_object(this)]() { request->write_pending_ = false; });

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::AppendBody(const void* buffer, uint32_t length) {
  {
    std::lock_guard<std::mutex> lock(body_mutex_);

    const size_t remaining = total_length_ > request_body_.size()
                                 ? total_length_ - request_body_.size()
                                 : 0;

    if (!remaining) {
      return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
    }

    if (length > remaining) {
      return X_ERROR_BUFFER_OVERFLOW;
    }

    if (buffer && length) {
      request_body_.append(static_cast<const char*>(buffer), length);
    }
  }
  body_cv_.notify_all();

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::AppendChunkedBody(const void* buffer, uint32_t length) {
  if (!buffer || !length) {
    return X_ERROR_SUCCESS;
  }

  {
    std::lock_guard<std::mutex> lock(body_mutex_);

    if (chunked_started_) {
      XELOGNETD("XHttp: {} {} dropped {} bytes after the last chunk", verb_,
                path_, length);
      return X_ERROR_SUCCESS;
    }

    chunked_raw_.append(static_cast<const char*>(buffer), length);

    std::string decoded;
    const ChunkedResult result = DecodeChunked(chunked_raw_, decoded);

    // Keep collecting until the last chunk.
    if (result == ChunkedResult::kIncomplete) {
      return X_ERROR_SUCCESS;
    }

    // Not framed after all: take what was written as the whole body.
    request_body_ = result == ChunkedResult::kInvalid ? std::move(chunked_raw_)
                                                      : std::move(decoded);
    chunked_raw_.clear();
    chunked_started_ = true;
    total_length_ = static_cast<uint32_t>(request_body_.size());
  }

  XELOGNETD("XHttp: {} {} chunked body complete ({} bytes)", verb_, path_,
            total_length_);

  StartWorker();

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::Receive() {
  if (state_ != State::kSent) {
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  state_ = State::kReceiving;

  std::lock_guard<std::mutex> lock(response_mutex_);
  receive_called_ = true;

  if (response_done_) {
    PostResponse();
  }

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::SetRedirectOption(uint32_t option, uint32_t value) {
  if (option == X_XHTTP_OPTION_MAX_REDIRECTS) {
    max_redirects_ = value;
    return X_ERROR_SUCCESS;
  }

  if (value == X_XHTTP_OPTION_REDIRECT_POLICY_NEVER) {
    return max_redirects_ ? XHTTP_ERROR_INVALID_OPTION : X_ERROR_SUCCESS;
  }

  if (value > X_XHTTP_OPTION_REDIRECT_POLICY_NO_SCHEME_CHANGES) {
    return XHTTP_ERROR_INVALID_OPTION;
  }

  redirect_policy_ = value;

  if (!max_redirects_) {
    max_redirects_ = kDefaultMaxRedirects;
  }

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::QueryRedirectOption(uint32_t option) const {
  if (option == X_XHTTP_OPTION_MAX_REDIRECTS) {
    return max_redirects_;
  }

  return max_redirects_ ? redirect_policy_
                        : X_XHTTP_OPTION_REDIRECT_POLICY_NEVER;
}

uint32_t XHttpRequest::Read(void* buffer, uint32_t buffer_guest_address,
                            uint32_t bytes_to_read) {
  if (state_ != State::kHeadersReceived) {
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  const size_t remaining = response_body_.size() - read_offset_;
  const size_t to_copy =
      buffer ? std::min<size_t>(remaining, bytes_to_read) : 0;

  if (to_copy) {
    std::memcpy(buffer, response_body_.data() + read_offset_, to_copy);
    read_offset_ += to_copy;
  }

  Post(X_XHTTP_CALLBACK_STATUS_READ_COMPLETE,
       to_copy ? buffer_guest_address : 0, static_cast<uint32_t>(to_copy), {});

  return X_ERROR_SUCCESS;
}

}  // namespace kernel
}  // namespace xe
