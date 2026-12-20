/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_OFFERS_OBJECT_JSON_H_
#define XENIA_KERNEL_OFFERS_OBJECT_JSON_H_

#include <string>
#include <vector>

#include "xenia/kernel/json/base_object_json.h"
#include "xenia/kernel/xnet.h"

namespace xe {
namespace kernel {

struct MarketplaceContentOfferInfo {
  uint64_t offer_id;
  uint32_t offer_type;
  uint8_t content_id[X_MARKETPLACE_CONTENT_ID_LEN];
  bool is_unrestricted_license;
  uint32_t license_mask;
  uint32_t title_id;
  uint32_t content_category;
  bool user_has_purchased;
  uint32_t package_size;
  uint32_t install_size;
  uint32_t asset_id;
  uint32_t purchase_quantity;
  uint32_t points_price;
  std::u16string offer_name;
  std::u16string title_name;
  std::u16string sell_text;
  std::u16string currency_price;
};

class OffersObjectJSON : public BaseObjectJSON {
 public:
  using BaseObjectJSON::Deserialize;
  using BaseObjectJSON::Serialize;

  OffersObjectJSON();
  virtual ~OffersObjectJSON();

  virtual bool Deserialize(const rapidjson::Value& obj);
  virtual bool Serialize(
      rapidjson::PrettyWriter<rapidjson::StringBuffer>* writer) const;

  const std::vector<MarketplaceContentOfferInfo>& Offers() const {
    return offers_;
  }
  void Offers(const std::vector<MarketplaceContentOfferInfo>& offers) {
    offers_ = offers;
  }

 private:
  std::vector<MarketplaceContentOfferInfo> offers_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_OFFERS_OBJECT_JSON_H_
