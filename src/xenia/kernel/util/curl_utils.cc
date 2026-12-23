/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/curl_utils.h"

#include "xenia/base/platform.h"

#if XE_PLATFORM_LINUX
// Generated from third_party/cacert/cacert.pem (third_party/CMakeLists.txt).
extern "C" const unsigned char xe_cacert_pem[];
extern "C" const size_t xe_cacert_pem_size;
#endif

namespace xe {
namespace kernel {
namespace util {

CURLcode SetCurlCABundle(CURL* curl) {
#if XE_PLATFORM_LINUX
  curl_blob blob = {};
  blob.data = const_cast<unsigned char*>(xe_cacert_pem);
  blob.len = xe_cacert_pem_size;
  blob.flags = CURL_BLOB_NOCOPY;

  const CURLcode result = curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
  if (result != CURLE_OK) {
    return result;
  }

  // Also trust the OS store (/etc/ssl/certs etc.) so roots added after this
  // build still verify. curl continues with the bundle if loading it fails.
  return curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS,
                          static_cast<long>(CURLSSLOPT_NATIVE_CA));
#else
  return CURLE_OK;
#endif
}

std::string GetUrlPart(const std::string& url, CURLUPart part,
                       unsigned int set_flags) {
  CURLU* handle = curl_url();
  char* value = nullptr;
  std::string result;

  if (curl_url_set(handle, CURLUPART_URL, url.c_str(), set_flags) ==
          CURLUE_OK &&
      curl_url_get(handle, part, &value, 0) == CURLUE_OK) {
    result = value;
  }

  curl_free(value);
  curl_url_cleanup(handle);

  return result;
}

}  // namespace util
}  // namespace kernel
}  // namespace xe
