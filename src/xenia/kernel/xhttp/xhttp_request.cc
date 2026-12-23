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
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/string_util.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/curl_utils.h"
#include "xenia/kernel/xhttp/xhttp_headers.h"
#include "xenia/kernel/xhttp/xhttp_request.h"
#include "xenia/kernel/xnet.h"
#include "xenia/kernel/xsocket.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

constexpr long kConnectTimeoutSeconds = 60;
constexpr uint32_t kDefaultMaxRedirects = 10;

constexpr auto kBodyPollInterval = std::chrono::milliseconds(50);

// Keep-alive and the host header.
constexpr uint32_t kDisableFeatureMask = 0x18;

enum class ChunkedResult { kComplete, kIncomplete, kInvalid };

static size_t OnCurlHeader(char* data, size_t size, size_t nitems,
                           void* clientp) {
  const size_t realsize = size * nitems;
  static_cast<XHttpRequest*>(clientp)->OnHeader(
      std::string_view(data, realsize));
  return realsize;
}

static size_t OnCurlBody(char* data, size_t size, size_t nmemb, void* clientp) {
  const size_t realsize = size * nmemb;
  static_cast<XHttpRequest*>(clientp)->OnBody(std::string_view(data, realsize));
  return realsize;
}

static uint32_t ParseStatusCode(std::string_view status_line) {
  const size_t space = status_line.find(' ');
  uint32_t status_code = 0;

  if (space != std::string_view::npos) {
    std::from_chars(status_line.data() + space + 1,
                    status_line.data() + status_line.size(), status_code);
  }

  return status_code;
}

static bool IsRedirectStatus(uint32_t status_code) {
  return (status_code >= 300 && status_code <= 303) || status_code == 305 ||
         status_code == 307;
}

static uint32_t CurlErrorToXHttp(CURLcode result, bool connected) {
  switch (result) {
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_RESOLVE_HOST:
      return X_WSA_ERROR::X_WSAHOST_NOT_FOUND;
    case CURLE_COULDNT_CONNECT:
      return X_WSA_ERROR::X_WSAEADDRNOTAVAIL;
    case CURLE_OPERATION_TIMEDOUT:
      return connected ? XHTTP_ERROR_TIMEOUT : X_WSA_ERROR::X_WSAEADDRNOTAVAIL;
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
  if (verb == "GET" && !body_length) {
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

static int OnCurlProgress(void* clientp, curl_off_t dltotal, curl_off_t dlnow,
                          curl_off_t ultotal, curl_off_t ulnow) {
  return static_cast<XHttpRequest*>(clientp)->ShouldAbort(
             static_cast<uint64_t>(dlnow), static_cast<uint64_t>(ulnow))
             ? 1
             : 0;
}

static bool IsRedirectAllowed(uint32_t policy, bool secure, bool to_secure) {
  switch (policy) {
    case X_XHTTP_OPTION_REDIRECT_POLICY_ALWAYS:
      return true;
    case X_XHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP:
      return !secure || to_secure;
    default:
      return secure == to_secure;
  }
}

static std::pair<std::string, uint16_t> GetUrlHost(const std::string& url) {
  const std::string host = util::GetUrlPart(url, CURLUPART_HOST);
  const std::string url_port = util::GetUrlPart(url, CURLUPART_PORT);

  uint16_t port = url.starts_with("https://") ? X_XHTTP_DEFAULT_HTTPS_PORT
                                              : X_XHTTP_DEFAULT_HTTP_PORT;

  if (!url_port.empty()) {
    port = xe::string_util::from_string<uint16_t>(url_port);
  }

  return {host, port};
}

struct RequestTarget {
  std::string url;
  std::string connect_to;
};

// Applies the host redirects, whose targets are a host or a URL.
static RequestTarget ResolveTarget(KernelState* kernel_state, bool secure,
                                   const std::string& host, uint16_t port,
                                   const std::string& path) {
  const std::string redirect =
      kernel_state->GetXboxLiveAPI()->GetHostRedirect(host);

  RequestTarget target;

  if (redirect.empty() || redirect == host) {
    target.url = fmt::format("{}://{}:{}{}", secure ? "https" : "http", host,
                             port, path);
  } else if (redirect.find("://") != std::string::npos) {
    target.url = redirect + path;
  } else {
    const std::string redirect_url = fmt::format("http://{}", redirect);
    std::string to_host = util::GetUrlPart(redirect_url, CURLUPART_HOST);
    std::string to_port = util::GetUrlPart(redirect_url, CURLUPART_PORT);

    if (to_host.empty()) {
      to_host = redirect;
    }

    if (to_port.empty()) {
      to_port = std::to_string(port == X_XHTTP_DEFAULT_HTTPS_PORT
                                   ? X_XHTTP_DEFAULT_HTTP_PORT
                                   : port);
    }

    // Curl adds a port that isn't the scheme's default to the host header.
    if (secure && port == X_XHTTP_DEFAULT_HTTPS_PORT) {
      port = X_XHTTP_DEFAULT_HTTP_PORT;
    }

    target.url = fmt::format("http://{}:{}{}", host, port, path);
    target.connect_to =
        fmt::format("{}:{}:{}:{}", host, port, to_host, to_port);
  }

  // Curl rejects raw spaces. Other URLs are sent as they are.
  if (util::GetUrlPart(target.url, CURLUPART_URL).empty()) {
    target.url = util::GetUrlPart(
        target.url, CURLUPART_URL,
        CURLU_ALLOW_SPACE | CURLU_URLENCODE | CURLU_PATH_AS_IS);
  }

  return target;
}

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
         xe::string_util::lower_ansi(header).find("chunked") !=
             std::string::npos;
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

    if (closed_) {
      return;
    }

    closed_ = true;
  }

  {
    std::lock_guard<std::mutex> lock(body_mutex_);
  }

  body_cv_.notify_all();

  // Pending completions hold a reference to the request, and through it to the
  // session that owns them.
  connection_->session()->Cancel(handle());
}

void XHttpRequest::Close() {
  Abort();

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

curl_slist* XHttpRequest::BuildCurlHeaders(bool same_host) const {
  curl_slist* headers = nullptr;
  for (const auto& header : request_headers_) {
    if (!same_host && (IsHeaderNamed(header, "Authorization") ||
                       IsHeaderNamed(header, "Cookie"))) {
      continue;
    }

    const size_t colon = header.find(':');

    // Curl drops a header without a value, unless it ends with a semicolon.
    if (colon != std::string::npos &&
        header.find_first_not_of(" \t", colon + 1) == std::string::npos) {
      headers =
          curl_slist_append(headers, (header.substr(0, colon) + ";").c_str());
      continue;
    }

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
  CURL* curl_handle = curl_easy_init();
  if (!curl_handle) {
    return XHTTP_ERROR_INTERNAL_ERROR;
  }

  char error_buffer[CURL_ERROR_SIZE] = {};

  util::SetCurlCABundle(curl_handle);
  curl_easy_setopt(curl_handle, CURLOPT_ERRORBUFFER, error_buffer);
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
  curl_easy_setopt(curl_handle, CURLOPT_XFERINFOFUNCTION, OnCurlProgress);
  curl_easy_setopt(curl_handle, CURLOPT_XFERINFODATA, this);

  curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);

  curl_easy_setopt(curl_handle, CURLOPT_PATH_AS_IS, 1L);

  curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, OnCurlBody);
  curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, this);
  curl_easy_setopt(curl_handle, CURLOPT_HEADERFUNCTION, OnCurlHeader);
  curl_easy_setopt(curl_handle, CURLOPT_HEADERDATA, this);
  curl_easy_setopt(curl_handle, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);

  RequestTarget target =
      ResolveTarget(kernel_state(), connection_->secure(), connection_->host(),
                    connection_->port(), path_);
  const auto [first_host, first_port] = GetUrlHost(target.url);
  bool same_host = true;
  long response_code = 0;
  std::string redirect_url;
  CURLcode result = CURLE_OK;

  // Redirects are followed here, as each host can have a host redirect.
  for (uint32_t redirects = 0;; ++redirects) {
    can_redirect_ = redirects < max_redirects_;

    curl_slist* headers = BuildCurlHeaders(same_host);
    curl_slist* connect_to =
        target.connect_to.empty()
            ? nullptr
            : curl_slist_append(nullptr, target.connect_to.c_str());

    curl_easy_setopt(curl_handle, CURLOPT_URL, target.url.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl_handle, CURLOPT_CONNECT_TO, connect_to);

    XELOGNETD("XHTTP: {} {} {}", verb_, target.url, target.connect_to);

    transfer_connected_ = false;
    result = curl_easy_perform(curl_handle);

    curl_slist_free_all(headers);
    curl_slist_free_all(connect_to);

    // A body cut short by the server closing ends like a complete one.
    if (result == CURLE_PARTIAL_FILE) {
      XELOGNET("XHTTP: {} {} closed early: {}", verb_, target.url,
               error_buffer);
      result = CURLE_OK;
    }

    response_code = 0;
    redirect_url.clear();

    if (result == CURLE_OK) {
      curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &response_code);
    }

    if (IsRedirectStatus(static_cast<uint32_t>(response_code))) {
      char* location = nullptr;
      curl_easy_getinfo(curl_handle, CURLINFO_REDIRECT_URL, &location);
      redirect_url = location ? location : "";
    }

    if (redirect_url.empty() || !can_redirect_) {
      break;
    }

    const std::string scheme = util::GetUrlPart(redirect_url, CURLUPART_SCHEME);
    const bool secure = scheme == "https";

    // A host redirect can change the scheme, which isn't up to the policy.
    if ((!secure && scheme != "http") ||
        (!target.url.starts_with(scheme + "://") &&
         !IsRedirectAllowed(redirect_policy_, connection_->secure(), secure))) {
      result = CURLE_UNSUPPORTED_PROTOCOL;
      break;
    }

    // A POST becomes a GET, which still has the body.
    if (response_code != 307 && verb_ == "POST") {
      SetCurlMethod(curl_handle, "GET", total_length_);
    }

    SeekBody(0);

    const auto [host, port] = GetUrlHost(redirect_url);
    const size_t path = redirect_url.find('/', scheme.size() + 3);

    target = ResolveTarget(
        kernel_state(), secure, host, port,
        path == std::string::npos ? "/" : redirect_url.substr(path));

    const auto [next_host, next_port] = GetUrlHost(target.url);
    same_host = xe_strcasecmp(next_host.c_str(), first_host.c_str()) == 0 &&
                next_port == first_port;
  }

  uint32_t error = X_ERROR_SUCCESS;

  if (result == CURLE_OK) {
    curl_off_t body_size = 0;
    curl_easy_getinfo(curl_handle, CURLINFO_SIZE_DOWNLOAD_T, &body_size);

    XELOGNET("XHTTP: {} {} -> status {} ({} body bytes)", verb_, target.url,
             response_code, body_size);

    if (!redirect_url.empty()) {
      XELOGNET("XHTTP: Redirect to {} not followed", redirect_url);
    }
  } else if (result == CURLE_ABORTED_BY_CALLBACK &&
             (closed_ || transfer_cancelled_)) {
    error = CurlErrorToXHttp(result, transfer_connected_);

    XELOGNET("XHTTP: {} {} cancelled", verb_, target.url);
  } else {
    if (timed_out_) {
      result = CURLE_OPERATION_TIMEDOUT;
    }

    error = CurlErrorToXHttp(result, transfer_connected_);

    const bool use_error_buffer =
        error_buffer[0] && result != CURLE_COULDNT_CONNECT && !timed_out_;

    XELOGE("XHTTP: {} {} failed, CURL error {}: {}", verb_, target.url,
           static_cast<uint32_t>(result),
           use_error_buffer ? error_buffer : curl_easy_strerror(result));
  }

  curl_easy_cleanup(curl_handle);

  return error;
}

uint32_t XHttpRequest::Send(const char* headers, uint32_t headers_length,
                            const void* optional, uint32_t optional_length,
                            uint32_t total_length, uint32_t context) {
  if (!total_length && (optional || optional_length)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  {
    std::unique_lock<std::mutex> lock(response_mutex_);

    if (transfer_active_ && !headers_ready_) {
      return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
    }

    transfer_cancelled_ = true;

    while (transfer_active_) {
      lock.unlock();
      xe::threading::Sleep(std::chrono::milliseconds(1));
      lock.lock();
    }

    transfer_cancelled_ = false;

    if (closed_) {
      return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
    }

    ResetTransfer();
    transfer_active_ = true;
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

    XELOGNETD("XHTTP: {} {} uses a chunked body, waiting for the last chunk",
              verb_, path_);

    OnConnected();
  }

  StartWorker();

  return X_ERROR_SUCCESS;
}

void XHttpRequest::ResetTransfer() {
  connection_->session()->Cancel(handle());

  request_headers_.clear();

  {
    std::lock_guard<std::mutex> lock(body_mutex_);
    request_body_.clear();
    body_offset_ = 0;
    total_length_ = 0;
    chunked_ = false;
    chunked_complete_ = false;
    chunked_raw_.clear();
  }

  write_pending_ = false;
  read_pending_ = false;
  wait_start_.store({});
  timed_out_ = false;

  connected_ = false;
  headers_ready_ = false;
  response_done_ = false;
  response_error_ = X_ERROR_SUCCESS;

  status_code_ = 0;
  response_headers_.clear();
  response_body_.clear();
  read_offset_ = 0;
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
  uint32_t error = X_ERROR_SUCCESS;

  if (chunked_) {
    std::unique_lock<std::mutex> lock(body_mutex_);

    if (!WaitForBody(lock, [this]() { return chunked_complete_; })) {
      error = timed_out_ ? XHTTP_ERROR_TIMEOUT : XHTTP_ERROR_CONNECTION_ERROR;

      XELOGNET("XHTTP: {} {} not sent, its chunked body wasn't completed",
               verb_, path_);
    }
  }

  if (!error) {
    error = Perform();
  }

  std::lock_guard<std::mutex> lock(response_mutex_);

  transfer_active_ = false;

  if (!connected_) {
    Post(X_XHTTP_CALLBACK_STATUS_REQUEST_ERROR, 0, 0,
         {X_XHTTP_API_SEND_REQUEST,
          error ? error : XHTTP_ERROR_CONNECTION_ERROR});
    return;
  }

  response_done_ = true;
  response_error_ = error;

  if (headers_ready_) {
    if (read_pending_) {
      CompleteRead();
    }
  } else if (!error) {
    SetHeadersReady();
  } else if (state_ == State::kReceiving) {
    PostResponse();
  }
}

void XHttpRequest::OnConnected() {
  std::lock_guard<std::mutex> lock(response_mutex_);

  transfer_connected_ = true;
  last_progress_ = std::chrono::steady_clock::now();

  if (connected_) {
    return;
  }

  connected_ = true;

  Post(X_XHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, 0, 0, {},
       [request = retain_object(this)]() { request->state_ = State::kSent; });
}

void XHttpRequest::OnHeader(std::string_view line) {
  std::lock_guard<std::mutex> lock(response_mutex_);

  // The trailers of a chunked body are dropped.
  if (headers_ready_) {
    return;
  }

  if (line.starts_with("HTTP/")) {
    response_headers_.clear();
    response_body_.clear();
    status_code_ = ParseStatusCode(line);
  }

  response_headers_.append(line);

  const bool last_line = line == "\r\n" || line == "\n";

  if (last_line && status_code_ >= 200 &&
      !(can_redirect_ && IsRedirectStatus(status_code_))) {
    SetHeadersReady();
  }
}

void XHttpRequest::OnBody(std::string_view data) {
  std::lock_guard<std::mutex> lock(response_mutex_);

  response_body_.append(data);

  if (read_pending_) {
    CompleteRead();
  }
}

void XHttpRequest::SetHeadersReady() {
  headers_ready_ = true;

  if (state_ == State::kReceiving) {
    PostResponse();
  }
}

void XHttpRequest::PostResponse() {
  wait_start_.store({});

  if (!headers_ready_) {
    Post(X_XHTTP_CALLBACK_STATUS_REQUEST_ERROR, 0, 0,
         {X_XHTTP_API_RECEIVE_RESPONSE, response_error_});
    return;
  }

  Post(X_XHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, 0, 0, {},
       [request = retain_object(this)]() {
         request->state_ = State::kHeadersReceived;
       });
}

bool XHttpRequest::WaitForBody(std::unique_lock<std::mutex>& lock,
                               const std::function<bool()>& ready) {
  while (!closed_ && !transfer_cancelled_) {
    if (ready()) {
      last_progress_ = std::chrono::steady_clock::now();
      return true;
    }

    if (HasTimedOut()) {
      timed_out_ = true;
      return false;
    }

    body_cv_.wait_for(lock, kBodyPollInterval);
  }

  return false;
}

size_t XHttpRequest::ReadBody(char* buffer, size_t size) {
  std::unique_lock<std::mutex> lock(body_mutex_);

  const bool ready = WaitForBody(lock, [this]() {
    return body_offset_ < request_body_.size() ||
           request_body_.size() >= total_length_;
  });

  if (!ready) {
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

bool XHttpRequest::HasTimedOut() const {
  const uint32_t timeout_ms = receive_timeout_ms_;
  const std::chrono::steady_clock::time_point wait_start = wait_start_;

  // Only a pending receive or read can time out.
  if (!timeout_ms || wait_start == std::chrono::steady_clock::time_point()) {
    return false;
  }

  return std::chrono::steady_clock::now() -
             std::max(last_progress_, wait_start) >=
         std::chrono::milliseconds(timeout_ms);
}

bool XHttpRequest::ShouldAbort(uint64_t downloaded, uint64_t uploaded) {
  if (closed_ || transfer_cancelled_) {
    return true;
  }

  if (!transfer_connected_ || downloaded != last_downloaded_ ||
      uploaded != last_uploaded_) {
    last_downloaded_ = downloaded;
    last_uploaded_ = uploaded;
    last_progress_ = std::chrono::steady_clock::now();
    return false;
  }

  timed_out_ = HasTimedOut();

  return timed_out_;
}

uint32_t XHttpRequest::Write(const void* buffer, uint32_t bytes_to_write) {
  // Curl is still waiting on ReadBody, so keep accepting the remaining bytes.
  const State state = state_;
  if ((state != State::kSent && state != State::kReceiving) || write_pending_) {
    XELOGNETD("XHTTP: WriteData rejected (state {}, write pending {})",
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

    if (chunked_complete_) {
      XELOGNETD("XHTTP: {} {} dropped {} bytes after the last chunk", verb_,
                path_, length);
      return X_ERROR_SUCCESS;
    }

    chunked_raw_.append(static_cast<const char*>(buffer), length);

    std::string decoded;
    const ChunkedResult result = DecodeChunked(chunked_raw_, decoded);

    if (result == ChunkedResult::kIncomplete) {
      return X_ERROR_SUCCESS;
    }

    // Not framed after all: take what was written as the whole body.
    request_body_ = result == ChunkedResult::kInvalid ? std::move(chunked_raw_)
                                                      : std::move(decoded);
    chunked_raw_.clear();
    chunked_complete_ = true;
    total_length_ = static_cast<uint32_t>(request_body_.size());
  }
  body_cv_.notify_all();

  XELOGNETD("XHTTP: {} {} chunked body complete ({} bytes)", verb_, path_,
            total_length_);

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::Receive() {
  std::lock_guard<std::mutex> lock(response_mutex_);

  if (state_ != State::kSent) {
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  wait_start_ = std::chrono::steady_clock::now();
  state_ = State::kReceiving;

  if (headers_ready_ || response_done_) {
    PostResponse();
  }

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::SetOption(uint32_t option, uint32_t value) {
  if (option == X_XHTTP_OPTION_RECEIVE_TIMEOUT) {
    receive_timeout_ms_ = value;
    return X_ERROR_SUCCESS;
  }

  if (option == X_XHTTP_OPTION_DISABLE_FEATURE) {
    if (value & ~kDisableFeatureMask) {
      return X_ERROR_INVALID_PARAMETER;
    }

    disabled_features_ |= value;
    return X_ERROR_SUCCESS;
  }

  if (option == X_XHTTP_OPTION_MAX_STATUS_CONTINUE) {
    max_status_continue_ = value;
    return X_ERROR_SUCCESS;
  }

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

uint32_t XHttpRequest::QueryOption(uint32_t option, uint32_t* value) const {
  // Every transfer uses its own connection.
  if (option == X_XHTTP_OPTION_KEEP_CONNECTION) {
    *value = 0;
    return X_ERROR_SUCCESS;
  }

  if (state_ != State::kOpened) {
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  switch (option) {
    case X_XHTTP_OPTION_RECEIVE_TIMEOUT:
      *value = receive_timeout_ms_;
      break;
    case X_XHTTP_OPTION_DISABLE_FEATURE:
      *value = disabled_features_;
      break;
    case X_XHTTP_OPTION_REDIRECT_POLICY:
      *value = max_redirects_ ? redirect_policy_
                              : X_XHTTP_OPTION_REDIRECT_POLICY_NEVER;
      break;
    case X_XHTTP_OPTION_MAX_REDIRECTS:
      *value = max_redirects_;
      break;
    case X_XHTTP_OPTION_MAX_STATUS_CONTINUE:
      *value = max_status_continue_;
      break;
    default:
      return XHTTP_ERROR_INVALID_OPTION;
  }

  return X_ERROR_SUCCESS;
}

uint32_t XHttpRequest::Read(void* buffer, uint32_t buffer_guest_address,
                            uint32_t bytes_to_read) {
  std::lock_guard<std::mutex> lock(response_mutex_);

  if (state_ != State::kHeadersReceived || read_pending_) {
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  read_pending_ = true;
  read_buffer_ = buffer;
  read_buffer_address_ = buffer_guest_address;
  read_length_ = buffer ? bytes_to_read : 0;

  if (!read_length_ || read_offset_ < response_body_.size() || response_done_) {
    CompleteRead();
  } else {
    wait_start_ = std::chrono::steady_clock::now();
  }

  return X_ERROR_SUCCESS;
}

void XHttpRequest::CompleteRead() {
  read_pending_ = false;
  wait_start_.store({});

  std::string data = TakeBody(read_length_);
  const uint32_t length = static_cast<uint32_t>(data.size());

  if (!length && read_length_ && response_error_) {
    Post(X_XHTTP_CALLBACK_STATUS_REQUEST_ERROR, 0, 0,
         {X_XHTTP_API_READ_DATA, response_error_});
    return;
  }

  // Copied on delivery, as the buffer can be gone once the request is closed.
  Post(X_XHTTP_CALLBACK_STATUS_READ_COMPLETE, length ? read_buffer_address_ : 0,
       length, {}, [buffer = read_buffer_, data = std::move(data)]() {
         std::memcpy(buffer, data.data(), data.size());
       });
}

std::string XHttpRequest::TakeBody(uint32_t length) {
  std::string data = response_body_.substr(read_offset_, length);
  read_offset_ += data.size();

  if (read_offset_ >= response_body_.size() / 2) {
    response_body_.erase(0, read_offset_);
    read_offset_ = 0;
  }

  return data;
}

}  // namespace kernel
}  // namespace xe
