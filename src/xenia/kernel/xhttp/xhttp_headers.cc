/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "third_party/date/include/date/date.h"

#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/util/curl_utils.h"
#include "xenia/kernel/xhttp/xhttp_headers.h"
#include "xenia/kernel/xhttp/xhttp_request.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

enum class HeaderType { kString, kNumber, kHexNumber, kDate };

struct StandardHeader {
  const char* name;
  HeaderType type;
};

// Indexed by info level. 22 is RAW_HEADERS_CRLF as an info level, so Location
// can only be asked for by name.
constexpr StandardHeader kStandardHeaders[] = {
    {"Accept", HeaderType::kString},
    {"Accept-Charset", HeaderType::kString},
    {"Accept-Encoding", HeaderType::kString},
    {"Accept-Language", HeaderType::kString},
    {"Accept-Ranges", HeaderType::kString},
    {"Allow", HeaderType::kString},
    {"Cache-Control", HeaderType::kString},
    {"Connection", HeaderType::kString},
    {"Content-Language", HeaderType::kString},
    {"Content-Length", HeaderType::kNumber},
    {"Content-Transfer-Encoding", HeaderType::kString},
    {"Content-Type", HeaderType::kString},
    {"Date", HeaderType::kDate},
    {"Expires", HeaderType::kDate},
    {"Ext", HeaderType::kString},
    {"Host", HeaderType::kString},
    {"If-Match", HeaderType::kString},
    {"If-Modified-Since", HeaderType::kDate},
    {"If-None-Match", HeaderType::kString},
    {"If-Range", HeaderType::kString},
    {"If-Unmodified-Since", HeaderType::kDate},
    {"Last-Modified", HeaderType::kDate},
    {"Location", HeaderType::kString},
    {"Man", HeaderType::kString},
    {"MIME-Version", HeaderType::kString},
    {"MX", HeaderType::kNumber},
    {"NT", HeaderType::kString},
    {"NTS", HeaderType::kString},
    {"Range", HeaderType::kString},
    {"Referer", HeaderType::kString},
    {"Server", HeaderType::kString},
    {"SEQ", HeaderType::kNumber},
    {"SID", HeaderType::kString},
    {"ST", HeaderType::kString},
    {"Timeout", HeaderType::kString},
    {"Transfer-Encoding", HeaderType::kString},
    {"Unless-Modified-Since", HeaderType::kDate},
    {"User-Agent", HeaderType::kString},
    {"USN", HeaderType::kString},
    {"X-Delay", HeaderType::kNumber},
    {"X-DelayFlags", HeaderType::kHexNumber},
    {"X-Err", HeaderType::kHexNumber},
    {"Content-Range", HeaderType::kString},
};
static_assert(std::size(kStandardHeaders) == X_XHTTP_QUERY_MAX + 1);

struct X_SYSTEMTIME {
  xe::be<uint16_t> year;
  xe::be<uint16_t> month;
  xe::be<uint16_t> day_of_week;
  xe::be<uint16_t> day;
  xe::be<uint16_t> hour;
  xe::be<uint16_t> minute;
  xe::be<uint16_t> second;
  xe::be<uint16_t> milliseconds;
};
static_assert_size(X_SYSTEMTIME, 0x10);

// Case-insensitive, as header names are. index picks among repeated headers.
static bool FindHeaderValue(const std::string& raw_headers, const char* name,
                            std::string* out_value, uint32_t index = 0) {
  for (const auto& line : SplitHeaderLines(raw_headers)) {
    if (!IsHeaderNamed(line, name)) {
      continue;
    }

    if (index) {
      --index;
      continue;
    }

    const size_t value_start = line.find_first_not_of(' ', line.find(':') + 1);
    *out_value = value_start == std::string_view::npos
                     ? std::string()
                     : std::string(line.substr(value_start));
    return true;
  }

  return false;
}

// Info level of a header name, -1 if it isn't a standard header.
static int FindStandardHeader(const char* name) {
  for (size_t i = 0; i < std::size(kStandardHeaders); ++i) {
    if (xe::utf8::equal_case(kStandardHeaders[i].name, name)) {
      return static_cast<int>(i);
    }
  }

  return -1;
}

static uint32_t CopyHeaderString(const std::string& value, uint8_t* buffer,
                                 xe::be<uint32_t>* buffer_length_ptr,
                                 bool count_terminator = false) {
  const uint32_t required_size = static_cast<uint32_t>(value.size() + 1);

  if (!buffer || *buffer_length_ptr < required_size) {
    *buffer_length_ptr = required_size;
    return X_ERROR_INSUFFICIENT_BUFFER;
  }

  xe::string_util::copy_truncating(reinterpret_cast<char*>(buffer), value,
                                   required_size);
  *buffer_length_ptr =
      count_terminator ? required_size : static_cast<uint32_t>(value.size());

  return X_ERROR_SUCCESS;
}

// Returned as 64 bits when the buffer fits them.
static uint32_t CopyHeaderNumber(uint64_t value, uint8_t* buffer,
                                 xe::be<uint32_t>* buffer_length_ptr) {
  const uint32_t buffer_size = *buffer_length_ptr;

  if (!buffer || buffer_size < sizeof(uint32_t)) {
    *buffer_length_ptr = sizeof(uint32_t);
    return X_ERROR_INSUFFICIENT_BUFFER;
  }

  if (buffer_size >= sizeof(uint64_t)) {
    xe::store_and_swap<uint64_t>(buffer, value);
    *buffer_length_ptr = sizeof(uint64_t);
  } else {
    xe::store_and_swap<uint32_t>(buffer, static_cast<uint32_t>(value));
    *buffer_length_ptr = sizeof(uint32_t);
  }

  return X_ERROR_SUCCESS;
}

static X_SYSTEMTIME ToSystemTime(std::time_t time) {
  const auto time_point = std::chrono::system_clock::from_time_t(time);
  const auto days = date::floor<date::days>(time_point);
  const date::year_month_day ymd{days};
  const date::hh_mm_ss hms{
      date::floor<std::chrono::seconds>(time_point - days)};

  X_SYSTEMTIME system_time = {};
  system_time.year = static_cast<int>(ymd.year());
  system_time.month = static_cast<unsigned>(ymd.month());
  system_time.day_of_week = date::weekday{days}.c_encoding();
  system_time.day = static_cast<unsigned>(ymd.day());
  system_time.hour = hms.hours().count();
  system_time.minute = hms.minutes().count();
  system_time.second = static_cast<uint16_t>(hms.seconds().count());

  return system_time;
}

std::vector<std::string_view> SplitHeaderLines(std::string_view raw_headers) {
  // Headers may not be valid UTF-8, which utf8::split throws on.
  std::vector<std::string_view> lines;

  while (!raw_headers.empty()) {
    const size_t line_end = raw_headers.find_first_of("\r\n");

    if (line_end != 0) {
      lines.push_back(raw_headers.substr(0, line_end));
    }

    if (line_end == std::string_view::npos) {
      break;
    }

    raw_headers.remove_prefix(line_end + 1);
  }

  return lines;
}

bool IsHeaderNamed(std::string_view line, const char* name) {
  const size_t colon = line.find(':');

  return colon != std::string_view::npos &&
         xe::utf8::equal_case(line.substr(0, colon), name);
}

// Each standard header has one type and only takes the flags for it, an
// unknown one is HEADER_NOT_FOUND.
uint32_t XHttpRequest::QueryHeaders(uint32_t info_level, const char* name,
                                    uint8_t* buffer,
                                    xe::be<uint32_t>* buffer_length_ptr,
                                    xe::be<uint32_t>* index_ptr) {
  if (!buffer_length_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const bool request_headers =
      (info_level & X_XHTTP_QUERY_FLAG_REQUEST_HEADERS) != 0;
  const uint32_t modifiers = info_level & X_XHTTP_QUERY_MODIFIER_FLAGS;
  const bool headers_received = state_ == State::kHeadersReceived;
  uint32_t attribute = info_level & X_XHTTP_QUERY_ATTRIBUTE_MASK;

  XELOGNETD("XHttp QueryHeaders: info_level={:08X} name={}", info_level,
            name ? name : "");

  if ((attribute == X_XHTTP_QUERY_CUSTOM) != (name != nullptr) ||
      (modifiers & (modifiers - 1))) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // Only the request headers can be asked for before the response.
  if (!request_headers && !headers_received) {
    return XHTTP_ERROR_INCORRECT_HANDLE_STATE;
  }

  switch (attribute) {
    case X_XHTTP_QUERY_RAW_HEADERS_CRLF: {
      // The response's, even with REQUEST_HEADERS.
      if (!headers_received) {
        return X_ERROR_NOT_ENOUGH_MEMORY;
      }

      return CopyHeaderString(response_headers_, buffer, buffer_length_ptr);
    }
    case X_XHTTP_QUERY_STATUS_CODE: {
      if (request_headers || modifiers != X_XHTTP_QUERY_FLAG_NUMBER) {
        return X_ERROR_INVALID_PARAMETER;
      }

      if (!buffer || *buffer_length_ptr < sizeof(uint32_t)) {
        *buffer_length_ptr = sizeof(uint32_t);
        return X_ERROR_INSUFFICIENT_BUFFER;
      }

      xe::store_and_swap<uint32_t>(buffer, status_code_);
      *buffer_length_ptr = sizeof(uint32_t);

      return X_ERROR_SUCCESS;
    }
    case X_XHTTP_QUERY_CUSTOM: {
      const int standard = FindStandardHeader(name);

      if (standard >= 0) {
        attribute = static_cast<uint32_t>(standard);
        break;
      }

      // Headers outside the table can only be the response's.
      std::string value;
      if (request_headers ||
          !FindHeaderValue(response_headers_, name, &value,
                           index_ptr ? static_cast<uint32_t>(*index_ptr) : 0)) {
        return XHTTP_ERROR_HEADER_NOT_FOUND;
      }

      if (modifiers) {
        return X_ERROR_INVALID_PARAMETER;
      }

      return CopyHeaderString(value, buffer, buffer_length_ptr);
    }
    default: {
      if (attribute > X_XHTTP_QUERY_MAX) {
        return XHTTP_ERROR_INVALID_OPTION;
      }
    } break;
  }

  // The host is the only request header.
  if (request_headers) {
    if (attribute != X_XHTTP_QUERY_HOST) {
      return XHTTP_ERROR_INVALID_OPTION;
    }

    if (modifiers) {
      return X_ERROR_INVALID_PARAMETER;
    }

    // Unlike a response header, both lengths count the terminator.
    return CopyHeaderString(connection_->host(), buffer, buffer_length_ptr,
                            true);
  }

  const StandardHeader& header = kStandardHeaders[attribute];

  std::string value;
  if (!FindHeaderValue(response_headers_, header.name, &value)) {
    return XHTTP_ERROR_HEADER_NOT_FOUND;
  }

  switch (header.type) {
    case HeaderType::kString: {
      if (modifiers) {
        return X_ERROR_INVALID_PARAMETER;
      }

      return CopyHeaderString(value, buffer, buffer_length_ptr, true);
    }
    case HeaderType::kNumber:
    case HeaderType::kHexNumber: {
      if (modifiers != X_XHTTP_QUERY_FLAG_NUMBER) {
        return X_ERROR_INVALID_PARAMETER;
      }

      const int base = header.type == HeaderType::kHexNumber ? 16 : 10;

      return CopyHeaderNumber(std::strtoull(value.c_str(), nullptr, base),
                              buffer, buffer_length_ptr);
    }
    case HeaderType::kDate: {
      // As a SYSTEMTIME or FILETIME only.
      if (!modifiers || (modifiers & X_XHTTP_QUERY_FLAG_NUMBER)) {
        return X_ERROR_INVALID_PARAMETER;
      }

      const std::time_t time = curl_getdate(value.c_str(), nullptr);

      if (time == static_cast<std::time_t>(-1)) {
        return XHTTP_ERROR_HEADER_NOT_FOUND;
      }

      const bool system_time = (modifiers & X_XHTTP_QUERY_FLAG_SYSTEMTIME) != 0;
      const uint32_t size =
          system_time ? sizeof(X_SYSTEMTIME) : sizeof(X_FILETIME);

      if (!buffer || *buffer_length_ptr < size) {
        *buffer_length_ptr = size;
        return X_ERROR_INSUFFICIENT_BUFFER;
      }

      if (system_time) {
        *reinterpret_cast<X_SYSTEMTIME*>(buffer) = ToSystemTime(time);
      } else {
        *reinterpret_cast<X_FILETIME*>(buffer) = X_FILETIME(time);
      }

      *buffer_length_ptr = size;

      return X_ERROR_SUCCESS;
    }
  }

  return XHTTP_ERROR_HEADER_NOT_FOUND;
}

}  // namespace kernel
}  // namespace xe
