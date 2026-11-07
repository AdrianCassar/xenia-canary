/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cstring>
#include <regex>
#include <string>
#include <utility>

#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/curl_utils.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xhttp/xhttp.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

enum class X_INTERNET_SCHEME : uint32_t { HTTP = 1, HTTPS = 2 };

enum class X_URL_COMPONENTS { Full, Protocol, Host, Port, Path, Query };

// scheme://[user[:password]@]host[:port][/path][?query][#fragment].
static const std::wregex& UrlRegex() {
  static const std::wregex regex(
      LR"(([a-zA-Z]+)://(?:[^@/?#]*@)?([^/:]+)(?::([0-9]+))?(?:(/[^?#]*)([?#][\s\S]*)?)?)");
  return regex;
}

static std::string UnescapeUrl(const std::string& escaped) {
  std::string unescaped;
  int length = 0;

  char* output = curl_easy_unescape(nullptr, escaped.c_str(),
                                    static_cast<int>(escaped.size()), &length);

  if (output) {
    unescaped = std::string(output, length);
    curl_free(output);
  }

  return unescaped;
}

static uint32_t CrackUrlComponents(const std::u16string& url,
                                   uint32_t url_guest_address, bool wide,
                                   uint32_t flags,
                                   XHTTP_URL_COMPONENTS* url_components_ptr) {
  // X_ICU_ESCAPE is ignored, any other flag but X_ICU_DECODE fails.
  if (flags & ~(X_ICU_DECODE | X_ICU_ESCAPE)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const auto outputs = {std::pair(&url_components_ptr->scheme_ptr,
                                  &url_components_ptr->scheme_length),
                        std::pair(&url_components_ptr->host_name_ptr,
                                  &url_components_ptr->host_name_length),
                        std::pair(&url_components_ptr->url_path_ptr,
                                  &url_components_ptr->url_path_length),
                        std::pair(&url_components_ptr->extra_info_ptr,
                                  &url_components_ptr->extra_info_length)};

  bool insufficient_buffer = false;
  bool has_buffer = false;

  for (const auto& [component_ptr, component_length] : outputs) {
    if (!*component_ptr) {
      continue;
    }

    if (*component_length) {
      has_buffer = true;
    } else {
      insufficient_buffer = true;
    }
  }

  if ((flags & X_ICU_DECODE) && !has_buffer) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const uint32_t char_size =
      static_cast<uint32_t>(wide ? sizeof(char16_t) : sizeof(char));

  auto clear_component = [char_size](xe::be<uint32_t>& component_ptr,
                                     xe::be<uint32_t>& component_length) {
    if (component_ptr && component_length) {
      std::memset(kernel_memory()->TranslateVirtual(component_ptr), 0,
                  char_size);
    }

    component_length = 0;
  };

  // The user name and password are never returned, only cleared.
  clear_component(url_components_ptr->user_name_ptr,
                  url_components_ptr->user_name_length);
  clear_component(url_components_ptr->password_ptr,
                  url_components_ptr->password_length);

  // The query stays in the path unless the extra info is requested. 584D07D1
  // only requests the path and uses it for the request.
  const bool split_query = url_components_ptr->extra_info_length != 0;

  // Split first, since narrowing can add a '?'.
  const std::wstring wide_url(url.begin(), url.end());
  std::wsmatch matches;
  uint32_t error = X_ERROR_SUCCESS;

  if (std::regex_match(wide_url, matches, UrlRegex())) {
    for (size_t i = 0; i < matches.size(); ++i) {
      const X_URL_COMPONENTS current_component =
          static_cast<X_URL_COMPONENTS>(i);

      if (matches[i].matched) {
        size_t match_length = matches.length(i);

        if (!split_query) {
          if (current_component == X_URL_COMPONENTS::Path) {
            match_length = std::u16string::npos;
          } else if (current_component == X_URL_COMPONENTS::Query) {
            match_length = 0;
          }
        }

        const std::string component_data = xe::string_util::utf16_to_ansi(
            url.substr(matches.position(i), match_length));

        const uint32_t result_ptr =
            url_guest_address +
            static_cast<uint32_t>(matches.position(i)) * char_size;

        const uint32_t length = static_cast<uint32_t>(component_data.size());

        auto apply_component = [&](xe::be<uint32_t>& component_ptr,
                                   xe::be<uint32_t>& component_length) {
          if (!component_ptr) {
            if (component_length) {
              component_ptr = result_ptr;
              component_length = length;
            }
            return;
          }

          if (component_length < length + 1) {
            component_length = length + 1;
            insufficient_buffer = true;
            return;
          }

          const std::string processed_data = (flags & X_ICU_DECODE)
                                                 ? UnescapeUrl(component_data)
                                                 : component_data;

          if (wide) {
            const std::u16string processed_data_u16 =
                xe::string_util::ansi_to_utf16(processed_data);

            xe::string_util::copy_and_swap_truncating(
                kernel_memory()->TranslateVirtual<char16_t*>(component_ptr),
                processed_data_u16, component_length);
            component_length = static_cast<uint32_t>(processed_data_u16.size());
          } else {
            xe::string_util::copy_truncating(
                kernel_memory()->TranslateVirtual<char*>(component_ptr),
                processed_data.c_str(), component_length);
            component_length = static_cast<uint32_t>(processed_data.size());
          }
        };

        switch (current_component) {
          case X_URL_COMPONENTS::Full: {
            continue;
          }
          case X_URL_COMPONENTS::Protocol: {
            apply_component(url_components_ptr->scheme_ptr,
                            url_components_ptr->scheme_length);

            X_INTERNET_SCHEME scheme_type = {};

            if (utf8::equal_case(component_data, "http")) {
              scheme_type = X_INTERNET_SCHEME::HTTP;
              url_components_ptr->port = X_XHTTP_DEFAULT_HTTP_PORT;
            } else if (utf8::equal_case(component_data, "https")) {
              scheme_type = X_INTERNET_SCHEME::HTTPS;
              url_components_ptr->port = X_XHTTP_DEFAULT_HTTPS_PORT;
            }

            url_components_ptr->scheme = static_cast<uint32_t>(scheme_type);
          } break;
          case X_URL_COMPONENTS::Host: {
            apply_component(url_components_ptr->host_name_ptr,
                            url_components_ptr->host_name_length);
          } break;
          case X_URL_COMPONENTS::Port: {
            url_components_ptr->port =
                xe::string_util::from_string<uint16_t>(component_data);
          } break;
          case X_URL_COMPONENTS::Path: {
            apply_component(url_components_ptr->url_path_ptr,
                            url_components_ptr->url_path_length);
          } break;
          case X_URL_COMPONENTS::Query: {
            apply_component(url_components_ptr->extra_info_ptr,
                            url_components_ptr->extra_info_length);
          } break;
        }
      } else if (current_component == X_URL_COMPONENTS::Path) {
        clear_component(url_components_ptr->url_path_ptr,
                        url_components_ptr->url_path_length);
      } else if (current_component == X_URL_COMPONENTS::Query) {
        clear_component(url_components_ptr->extra_info_ptr,
                        url_components_ptr->extra_info_length);
      }
    }
  } else {
    error = X_ERROR_INVALID_PARAMETER;
  }

  // Return after processing so the component length is set
  if (insufficient_buffer) {
    error = X_ERROR_INSUFFICIENT_BUFFER;
  }

  return error;
}

namespace xhttp {

bool CrackUrl(const std::string& url, uint32_t url_guest_address,
              uint32_t url_length, uint32_t flags,
              XHTTP_URL_COMPONENTS* url_components_ptr) {
  if (!url_guest_address || !url_components_ptr ||
      url_components_ptr->struct_size != sizeof(XHTTP_URL_COMPONENTS)) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
    return false;
  }

  std::string url_to_process = url;

  if (url_length) {
    url_to_process = url.substr(0, url_length);
  }

  CURLU* curl_url_handle = curl_url();

  if (curl_url_handle) {
    CURLUcode rc =
        curl_url_set(curl_url_handle, CURLUPART_URL, url_to_process.c_str(), 0);

    // 545907D1 passes "/syfypatch.xml".
    if (rc) {
      XELOGW("XHttpCrackUrl: Invalid URL \"{}\" ({})", url_to_process,
             curl_url_strerror(rc));
      url_components_ptr->scheme = -1;
    }

    curl_url_cleanup(curl_url_handle);
  }

  const uint32_t result =
      CrackUrlComponents(xe::string_util::ansi_to_utf16(url_to_process),
                         url_guest_address, false, flags, url_components_ptr);

  if (result) {
    XThread::SetLastError(result);
  }

  return !result;
}

bool CrackUrlW(const std::u16string& url, uint32_t url_guest_address,
               uint32_t url_length, uint32_t flags,
               XHTTP_URL_COMPONENTS* url_components_ptr) {
  if (!url_guest_address || !url_components_ptr ||
      url_components_ptr->struct_size != sizeof(XHTTP_URL_COMPONENTS)) {
    XThread::SetLastError(X_ERROR_INVALID_PARAMETER);
    return false;
  }

  std::u16string url_to_process = url;

  if (url_length) {
    url_to_process = url.substr(0, url_length);
  }

  const uint32_t result = CrackUrlComponents(url_to_process, url_guest_address,
                                             true, flags, url_components_ptr);

  if (result) {
    XThread::SetLastError(result);
  }

  return !result;
}

}  // namespace xhttp

}  // namespace kernel
}  // namespace xe
