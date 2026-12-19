/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XHTTP_XHTTP_HEADERS_H_
#define XENIA_KERNEL_XHTTP_XHTTP_HEADERS_H_

#include <cstdint>
#include <string_view>
#include <vector>

namespace xe {
namespace kernel {

constexpr uint32_t X_XHTTP_QUERY_HOST = 15;
constexpr uint32_t X_XHTTP_QUERY_RAW_HEADERS_CRLF = 22;
constexpr uint32_t X_XHTTP_QUERY_MAX = 42;
constexpr uint32_t X_XHTTP_QUERY_STATUS_CODE = 0xFFFE;
constexpr uint32_t X_XHTTP_QUERY_CUSTOM = 0xFFFF;

constexpr uint32_t X_XHTTP_QUERY_FLAG_REQUEST_HEADERS = 0x80000000;
constexpr uint32_t X_XHTTP_QUERY_FLAG_SYSTEMTIME = 0x40000000;
constexpr uint32_t X_XHTTP_QUERY_FLAG_NUMBER = 0x20000000;
constexpr uint32_t X_XHTTP_QUERY_FLAG_FILETIME = 0x10000000;

// The info level is the low 27 bits, flags sit above it.
constexpr uint32_t X_XHTTP_QUERY_ATTRIBUTE_MASK = 0x07FFFFFF;
constexpr uint32_t X_XHTTP_QUERY_MODIFIER_FLAGS =
    X_XHTTP_QUERY_FLAG_SYSTEMTIME | X_XHTTP_QUERY_FLAG_NUMBER |
    X_XHTTP_QUERY_FLAG_FILETIME;

std::vector<std::string_view> SplitHeaderLines(std::string_view raw_headers);
bool IsHeaderNamed(std::string_view line, const char* name);

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XHTTP_XHTTP_HEADERS_H_
