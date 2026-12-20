/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/json/offers_object_json.h"

#include "xenia/base/string_util.h"

namespace xe {
namespace kernel {

OffersObjectJSON::OffersObjectJSON() : offers_({}) {}

OffersObjectJSON::~OffersObjectJSON() = default;

bool OffersObjectJSON::Deserialize(const rapidjson::Value& obj) {
  if (!obj.IsArray()) {
    return false;
  }

  for (const auto& offer_data : obj.GetArray()) {
    if (!offer_data.IsObject()) {
      continue;
    }

    MarketplaceContentOfferInfo offer = {};

    if (offer_data.HasMember("offer_id") && offer_data["offer_id"].IsString()) {
      const std::string offer_id = offer_data["offer_id"].GetString();

      if (!offer_id.empty()) {
        offer.offer_id = string_util::from_string<uint64_t>(offer_id, true);
      }
    }

    if (offer_data.HasMember("offer_type") &&
        offer_data["offer_type"].IsUint()) {
      offer.offer_type = offer_data["offer_type"].GetUint();
    }

    if (offer_data.HasMember("content_id") &&
        offer_data["content_id"].IsString()) {
      std::vector<uint8_t> content_id;

      if (string_util::hex_string_to_array(
              content_id, offer_data["content_id"].GetString()) &&
          content_id.size() == sizeof(offer.content_id)) {
        std::memcpy(offer.content_id, content_id.data(), content_id.size());
      }
    }

    if (offer_data.HasMember("is_unrestricted_license") &&
        offer_data["is_unrestricted_license"].IsBool()) {
      offer.is_unrestricted_license =
          offer_data["is_unrestricted_license"].GetBool();
    }

    if (offer_data.HasMember("license_mask") &&
        offer_data["license_mask"].IsUint()) {
      offer.license_mask = offer_data["license_mask"].GetUint();
    }

    if (offer_data.HasMember("content_category") &&
        offer_data["content_category"].IsUint()) {
      offer.content_category = offer_data["content_category"].GetUint();
    }

    if (offer_data.HasMember("user_has_purchased") &&
        offer_data["user_has_purchased"].IsBool()) {
      offer.user_has_purchased = offer_data["user_has_purchased"].GetBool();
    }

    if (offer_data.HasMember("package_size") &&
        offer_data["package_size"].IsUint()) {
      offer.package_size = offer_data["package_size"].GetUint();
    }

    if (offer_data.HasMember("install_size") &&
        offer_data["install_size"].IsUint()) {
      offer.install_size = offer_data["install_size"].GetUint();
    }

    if (offer_data.HasMember("asset_id") && offer_data["asset_id"].IsUint()) {
      offer.asset_id = offer_data["asset_id"].GetUint();
    }

    if (offer_data.HasMember("purchase_quantity") &&
        offer_data["purchase_quantity"].IsUint()) {
      offer.purchase_quantity = offer_data["purchase_quantity"].GetUint();
    }

    if (offer_data.HasMember("points_price") &&
        offer_data["points_price"].IsUint()) {
      offer.points_price = offer_data["points_price"].GetUint();
    }

    if (offer_data.HasMember("offer_name") &&
        offer_data["offer_name"].IsString()) {
      offer.offer_name = xe::to_utf16(offer_data["offer_name"].GetString());
    }

    if (offer_data.HasMember("sell_text") &&
        offer_data["sell_text"].IsString()) {
      offer.sell_text = xe::to_utf16(offer_data["sell_text"].GetString());
    }

    if (offer_data.HasMember("currency_price") &&
        offer_data["currency_price"].IsString()) {
      offer.currency_price =
          xe::to_utf16(offer_data["currency_price"].GetString());
    }

    offers_.push_back(offer);
  }

  return true;
}

bool OffersObjectJSON::Serialize(
    rapidjson::PrettyWriter<rapidjson::StringBuffer>* writer) const {
  return false;
}

}  // namespace kernel
}  // namespace xe
