/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_HOST_REDIRECTS_OBJECT_JSON_H_
#define XENIA_KERNEL_HOST_REDIRECTS_OBJECT_JSON_H_

#include <map>
#include <string>

#include "xenia/kernel/json/base_object_json.h"

namespace xe {
namespace kernel {
class HostRedirectsObjectJSON : public BaseObjectJSON {
 public:
  using BaseObjectJSON::Deserialize;
  using BaseObjectJSON::Serialize;

  HostRedirectsObjectJSON();
  virtual ~HostRedirectsObjectJSON();

  virtual bool Deserialize(const rapidjson::Value& obj);
  virtual bool Serialize(
      rapidjson::PrettyWriter<rapidjson::StringBuffer>* writer) const;

  const std::map<std::string, std::string>& HostRedirects() const {
    return host_redirects_;
  }

 private:
  std::map<std::string, std::string> host_redirects_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_HOST_REDIRECTS_OBJECT_JSON_H_
