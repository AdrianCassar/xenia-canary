/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/json/host_redirects_object_json.h"

#include "xenia/base/logging.h"

namespace xe {
namespace kernel {
HostRedirectsObjectJSON::HostRedirectsObjectJSON() : host_redirects_({}) {}

HostRedirectsObjectJSON::~HostRedirectsObjectJSON() = default;

bool HostRedirectsObjectJSON::Deserialize(const rapidjson::Value& obj) {
  if (!obj.IsObject()) {
    return false;
  }

  for (const auto& redirect : obj.GetObj()) {
    if (!redirect.value.IsString()) {
      XELOGE("Ignoring Host Redirect {}: target is not a string",
             redirect.name.GetString());
      continue;
    }

    host_redirects_[redirect.name.GetString()] = redirect.value.GetString();
  }

  return true;
}

bool HostRedirectsObjectJSON::Serialize(
    rapidjson::PrettyWriter<rapidjson::StringBuffer>* writer) const {
  return false;
}

}  // namespace kernel
}  // namespace xe
