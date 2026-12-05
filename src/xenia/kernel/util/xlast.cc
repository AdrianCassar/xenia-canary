/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

extern "C" {
#include "third_party/FFmpeg/libavutil/base64.h"
}

#include <sstream>

#include "third_party/zlib-ng/zlib-ng.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/kernel/util/presence_string_builder.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/xlast.h"
#include "xenia/kernel/xconfig.h"

namespace xe {
namespace kernel {
namespace util {

#pragma region XLastMatchmakingQuery

XLastMatchmakingQuery::XLastMatchmakingQuery() = default;
XLastMatchmakingQuery::XLastMatchmakingQuery(
    const pugi::xpath_node query_node) {
  node_ = query_node;
}

pugi::xml_node XLastMatchmakingQuery::GetQuery(uint32_t query_id) const {
  pugi::xml_node query_node;

  std::string xpath = fmt::format("Queries/Query[@id = \"{}\"]", query_id);

  query_node = node_.node().select_node(xpath.c_str()).node();

  return query_node;
}
std::vector<uint32_t> XLastMatchmakingQuery::GetSchema() const {
  return XLast::GetAllValuesFromNode(node_.parent().parent(), "Schema", "id");
}

std::vector<uint32_t> XLastMatchmakingQuery::GetConstants() const {
  return XLast::GetAllValuesFromNode(node_.parent().parent(), "Constants",
                                     "id");
}

std::string XLastMatchmakingQuery::GetName(uint32_t query_id) const {
  return GetQuery(query_id).attribute("friendlyName").value();
}

std::vector<uint32_t> XLastMatchmakingQuery::GetReturns(
    uint32_t query_id) const {
  return XLast::GetAllValuesFromNode(GetQuery(query_id), "Returns", "id");
}

std::vector<uint32_t> XLastMatchmakingQuery::GetParameters(
    uint32_t query_id) const {
  return XLast::GetAllValuesFromNode(GetQuery(query_id), "Parameters", "id");
}

std::vector<uint32_t> XLastMatchmakingQuery::GetFiltersLeft(
    uint32_t query_id) const {
  return XLast::GetAllValuesFromNode(GetQuery(query_id), "Filters", "left");
}

std::vector<uint32_t> XLastMatchmakingQuery::GetFiltersRight(
    uint32_t query_id) const {
  return XLast::GetAllValuesFromNode(GetQuery(query_id), "Filters", "right");
}

#pragma endregion

#pragma region XLastPropertiesQuery

XLastPropertiesQuery::XLastPropertiesQuery() = default;
XLastPropertiesQuery::XLastPropertiesQuery(const pugi::xpath_node query_node) {
  node_ = query_node;
}

std::vector<uint32_t> XLastPropertiesQuery::GetPropertyIDs() const {
  std::vector<uint32_t> result = {};

  for (pugi::xml_node child : node_.node().children()) {
    result.push_back(xe::string_util::from_string<uint32_t>(
        child.attribute("id").value(), true));
  }

  return result;
}

pugi::xml_node XLastPropertiesQuery::GetPropertyNode(
    uint32_t property_id) const {
  pugi::xml_node property_node;

  std::string xpath = fmt::format("Property[@id = \"0x{:08X}\"]", property_id);

  property_node = node_.node().select_node(xpath.c_str()).node();

  return property_node;
}

std::optional<std::string> XLastPropertiesQuery::GetPropertyFriendlyName(
    uint32_t property_id) const {
  std::optional<std::string> value = std::nullopt;

  pugi::xml_node property_node = GetPropertyNode(property_id);

  if (property_node) {
    value = property_node.attribute("friendlyName").as_string();
  }

  return value;
}

std::optional<uint32_t> XLastPropertiesQuery::GetPropertySize(
    uint32_t property_id) const {
  std::optional<uint32_t> value = std::nullopt;

  pugi::xml_node property_node = GetPropertyNode(property_id);

  if (property_node) {
    value = property_node.attribute("dataSize").as_uint();
  }

  return value;
}

std::optional<uint32_t> XLastPropertiesQuery::GetPropertyStringID(
    uint32_t property_id) const {
  std::optional<uint32_t> value = std::nullopt;

  pugi::xml_node property_node = GetPropertyNode(property_id);

  if (property_node) {
    value = property_node.attribute("stringId").as_uint();
  }

  return value;
}

pugi::xml_node XLastPropertiesQuery::GetPropertyFormat(
    uint32_t property_id) const {
  return GetPropertyNode(property_id).child("Format");
}

#pragma endregion

#pragma region XLastContextsQuery

XLastContextsQuery::XLastContextsQuery() = default;
XLastContextsQuery::XLastContextsQuery(const pugi::xpath_node query_node) {
  node_ = query_node;
}

std::vector<uint32_t> XLastContextsQuery::GetContextsIDs() const {
  std::vector<uint32_t> result = {};

  for (pugi::xml_node child : node_.node().children()) {
    result.push_back(xe::string_util::from_string<uint32_t>(
        child.attribute("id").value(), true));
  }

  return result;
}

pugi::xml_node XLastContextsQuery::GetContextNode(uint32_t property_id) const {
  pugi::xml_node property_node;

  std::string xpath = fmt::format("Context[@id = \"0x{:08X}\"]", property_id);

  property_node = node_.node().select_node(xpath.c_str()).node();

  return property_node;
}

std::optional<std::string> XLastContextsQuery::GetContextFriendlyName(
    uint32_t property_id) const {
  std::optional<std::string> value = std::nullopt;

  pugi::xml_node property_node = GetContextNode(property_id);

  if (property_node) {
    value = property_node.attribute("friendlyName").as_string();
  }

  return value;
}

std::optional<uint32_t> XLastContextsQuery::GetContextDefaultValue(
    uint32_t property_id) const {
  std::optional<uint32_t> value = std::nullopt;

  pugi::xml_node property_node = GetContextNode(property_id);

  if (property_node) {
    value = property_node.attribute("defaultValue").as_uint();
  }

  return value;
}

pugi::xml_node XLastContextsQuery::GetContextValueNode(uint32_t property_id,
                                                       uint32_t value) const {
  pugi::xml_node context_node = GetContextNode(property_id);

  pugi::xml_node context_value_node;

  std::string xpath = fmt::format("ContextValue[@value = \"{}\"]", value);

  if (context_node) {
    context_value_node = context_node.select_node(xpath.c_str()).node();
  }

  return context_value_node;
}

std::optional<uint32_t> XLastContextsQuery::GetContextValueStringID(
    uint32_t property_id, uint32_t value) const {
  pugi::xml_node context_value_node = GetContextValueNode(property_id, value);

  std::optional<uint32_t> string_id = std::nullopt;

  if (context_value_node) {
    string_id = context_value_node.attribute("stringId").as_uint();
  }

  return string_id;
}

#pragma endregion

#pragma region XLastGameModeQuery

XLastGameModeQuery::XLastGameModeQuery() = default;
XLastGameModeQuery::XLastGameModeQuery(const pugi::xpath_node query_node) {
  node_ = query_node;
}

std::vector<uint32_t> XLastGameModeQuery::GetGameModeValues() const {
  std::vector<uint32_t> result = {};

  for (pugi::xml_node child : node_.node().children()) {
    result.push_back(xe::string_util::from_string<uint32_t>(
        child.attribute("value").value(), false));
  }

  return result;
}

pugi::xml_node XLastGameModeQuery::GetGameModeNode(
    uint32_t gamemode_value) const {
  pugi::xml_node gamemode_node;

  std::string xpath = fmt::format("GameMode[@value = \"{}\"]", gamemode_value);
  gamemode_node = node_.node().select_node(xpath.c_str()).node();

  return gamemode_node;
}

std::optional<uint32_t> XLastGameModeQuery::GetGameModeDefaultValue() const {
  std::optional<uint32_t> value = std::nullopt;

  value = node_.node().attribute("defaultValue").as_uint();

  return value;
}

std::optional<std::string> XLastGameModeQuery::GetGameModeFriendlyName(
    uint32_t gamemode_value) const {
  std::optional<std::string> value = std::nullopt;

  pugi::xml_node gamemode_node = GetGameModeNode(gamemode_value);

  if (gamemode_node) {
    value = gamemode_node.attribute("friendlyName").as_string();
  }

  return value;
}

std::optional<uint32_t> XLastGameModeQuery::GetGameModeStringID(
    uint32_t value) const {
  pugi::xml_node context_value_node = GetGameModeNode(value);

  std::optional<uint32_t> string_id = std::nullopt;

  if (context_value_node) {
    string_id = context_value_node.attribute("stringId").as_uint();
  }

  return string_id;
}

#pragma endregion

#pragma region XLastStatsViewQuery

XLastStatsViewQuery::XLastStatsViewQuery() = default;
XLastStatsViewQuery::XLastStatsViewQuery(const pugi::xpath_node query_node) {
  node_ = query_node;
}

pugi::xml_node XLastStatsViewQuery::GetStatsViewNode(uint32_t view_id) const {
  pugi::xml_node stats_view_node;

  std::string xpath = fmt::format("StatsView[@id = \"{}\"]", view_id);
  stats_view_node = node_.node().select_node(xpath.c_str()).node();

  return stats_view_node;
}

std::optional<uint32_t> XLastStatsViewQuery::GetStatsViewStringID() const {
  std::optional<uint32_t> value = std::nullopt;

  value = node_.node().attribute("stringId").as_uint();

  return value;
}

std::optional<std::string> XLastStatsViewQuery::GetStatsViewFriendlyName()
    const {
  std::optional<std::string> value = std::nullopt;

  value = node_.node().attribute("friendlyName").as_string();

  return value;
}

std::optional<std::string> XLastStatsViewQuery::GetStatsViewResetType(
    uint32_t view_id) const {
  const pugi::xml_attribute reset_type =
      GetStatsViewNode(view_id).attribute("resetType");

  if (!reset_type) {
    return std::nullopt;
  }

  return reset_type.as_string();
}

#pragma endregion

XLast::XLast(const uint8_t* compressed_xml_data,
             const uint32_t compressed_data_size,
             const uint32_t decompressed_data_size) {
  if (!compressed_data_size || !decompressed_data_size) {
    XELOGW("XLast: Current title don't have any XLast XML data!");
    return;
  }

  xlast_compressed_xml_ = std::vector(
      compressed_xml_data, compressed_xml_data + compressed_data_size);

  parsed_xlast_ = std::make_unique<pugi::xml_document>();
  xlast_decompressed_xml_.resize(decompressed_data_size);

  zng_stream stream;
  stream.zalloc = Z_NULL;
  stream.zfree = Z_NULL;
  stream.opaque = Z_NULL;
  stream.avail_in = 0;
  stream.next_in = Z_NULL;

  int ret = zng_inflateInit2(
      &stream, 16 + MAX_WBITS);  // 16 + MAX_WBITS enables gzip decoding
  if (ret != Z_OK) {
    XELOGE("XLast: Error during Zlib stream init");
    return;
  }

  stream.avail_in = compressed_data_size;
  stream.next_in =
      reinterpret_cast<Bytef*>(const_cast<uint8_t*>(compressed_xml_data));
  stream.avail_out = decompressed_data_size;
  stream.next_out = reinterpret_cast<Bytef*>(xlast_decompressed_xml_.data());

  ret = zng_inflate(&stream, Z_NO_FLUSH);
  if (ret == Z_STREAM_ERROR) {
    XELOGE("XLast: Error during XLast decompression");
    zng_inflateEnd(&stream);
    return;
  }
  zng_inflateEnd(&stream);

  parse_result_ = parsed_xlast_->load_buffer(xlast_decompressed_xml_.data(),
                                             xlast_decompressed_xml_.size());
}

std::u16string XLast::GetTitleName() const {
  std::string xpath = "/XboxLiveSubmissionProject/GameConfigProject";

  if (!HasXLast()) {
    return u"";
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return u"";
  }

  return xe::to_utf16(node.node().attribute("titleName").as_string());
}

std::map<ProductInformationEntry, uint32_t>
XLast::GetProductInformationAttributes() const {
  std::map<ProductInformationEntry, uint32_t> attributes;

  std::string xpath =
      "/XboxLiveSubmissionProject/GameConfigProject/ProductInformation";

  if (!HasXLast()) {
    return attributes;
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return attributes;
  }

  const auto node_attributes = node.node().attributes();
  for (const auto& attribute : node_attributes) {
    const auto entry =
        product_information_entry_string_to_enum.find(attribute.name());
    if (entry == product_information_entry_string_to_enum.cend()) {
      XELOGW("GetProductInformationAttributes: Missing attribute: {}",
             attribute.name());
      continue;
    }

    std::string attribute_value = std::string(attribute.value());
    if (attribute_value.empty()) {
      XELOGW(
          "GetProductInformationAttributes: Attribute: {} Contains no value!",
          attribute.name());
      continue;
    }

    attributes.emplace(entry->second,
                       xe::string_util::from_string<uint32_t>(attribute_value));
  }

  return attributes;
}

std::vector<XLanguage> XLast::GetSupportedLanguages() const {
  std::vector<XLanguage> languages;

  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/LocalizedStrings");

  if (!HasXLast()) {
    return languages;
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return languages;
  }

  const auto locale = node.node().children("SupportedLocale");
  for (auto itr = locale.begin(); itr != locale.end(); itr++) {
    const std::string locale_name = itr->attribute("locale").as_string();

    for (const auto& language : language_mapping) {
      if (language.second == locale_name) {
        languages.push_back(language.first);
      }
    }
  }

  return languages;
}

std::optional<std::uint32_t> XLast::GetGameModeStringId(
    uint32_t game_mode_value) const {
  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/GameModes/"
      "GameMode[@value = \"{}\"]",
      game_mode_value);

  std::optional<uint32_t> value = std::nullopt;

  if (!HasXLast()) {
    return value;
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (node) {
    value = node.node().attribute("stringId").as_uint();
  }

  return value;
}

std::u16string XLast::GetLocalizedString(uint32_t string_id,
                                         XLanguage language) const {
  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/LocalizedStrings/"
      "LocalizedString[@id = \"{}\"]",
      string_id);

  if (!HasXLast()) {
    return u"";
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return u"";
  }

  const std::string locale_name = GetLocaleStringFromLanguage(language);
  const pugi::xml_node locale_node =
      node.node().find_child_by_attribute("locale", locale_name.c_str());

  if (!locale_node) {
    return u"";
  }

  return xe::to_utf16(locale_node.child_value());
}

const std::optional<uint32_t> XLast::GetPresenceStringId(
    const uint32_t context_id) {
  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/Presence/"
      "PresenceMode[@contextValue = \"{}\"]",
      context_id);

  std::optional<uint32_t> string_id = std::nullopt;

  if (!HasXLast()) {
    return string_id;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());

  if (node) {
    string_id = node.node().attribute("stringId").as_uint();
  }

  return string_id;
}

const std::u16string XLast::GetPresenceRawString(
    const xam::Property& presence_property) {
  const uint32_t presence_value = presence_property.get_data()->data.u32;

  const std::optional<uint32_t> presence_string_id =
      GetPresenceStringId(presence_value);

  std::u16string raw_presence = u"";

  if (presence_string_id.has_value()) {
    XLanguage desired_language =
        static_cast<XLanguage>(kernel_state()->xconfig()->ReadSetting<uint32_t>(
            XCONFIG_USER_CATEGORY, XCONFIG_USER_LANGUAGE));

    raw_presence =
        GetLocalizedString(presence_string_id.value(), desired_language);
  }

  return raw_presence;
}

XLastGameModeQuery* XLast::GetGameModeQuery() const {
  std::string xpath =
      fmt::format("/XboxLiveSubmissionProject/GameConfigProject/GameModes");

  XLastGameModeQuery* query = nullptr;

  if (!HasXLast()) {
    return query;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return query;
  }

  return new XLastGameModeQuery(node);
}

XLastContextsQuery* XLast::GetContextsQuery() const {
  std::string xpath =
      fmt::format("/XboxLiveSubmissionProject/GameConfigProject/Contexts");

  XLastContextsQuery* query = nullptr;

  if (!HasXLast()) {
    return query;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return query;
  }

  return new XLastContextsQuery(node);
}

XLastPropertiesQuery* XLast::GetPropertiesQuery() const {
  std::string xpath =
      fmt::format("/XboxLiveSubmissionProject/GameConfigProject/Properties");

  XLastPropertiesQuery* query = nullptr;

  if (!HasXLast()) {
    return query;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return query;
  }

  return new XLastPropertiesQuery(node);
}

XLastMatchmakingQuery* XLast::GetMatchmakingQuery() const {
  std::string xpath =
      fmt::format("/XboxLiveSubmissionProject/GameConfigProject/Matchmaking");

  XLastMatchmakingQuery* matchmaking = nullptr;

  if (!HasXLast()) {
    return matchmaking;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return matchmaking;
  }

  return new XLastMatchmakingQuery(node);
}

XLastStatsViewQuery* XLast::GetStatsViewQuery() const {
  std::string xpath =
      fmt::format("/XboxLiveSubmissionProject/GameConfigProject/StatsViews");

  XLastStatsViewQuery* stats_view = nullptr;

  if (!HasXLast()) {
    return stats_view;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return stats_view;
  }

  return new XLastStatsViewQuery(node);
}

std::vector<uint32_t> XLast::GetAllValuesFromNode(
    const pugi::xpath_node node, const std::string child_name,
    const std::string attribute_name) {
  std::vector<uint32_t> result{};

  const auto searched_child = node.node().child(child_name.c_str());

  for (pugi::xml_node_iterator itr = searched_child.begin();
       itr != searched_child.end(); itr++) {
    result.push_back(xe::string_util::from_string<uint32_t>(
        itr->attribute(attribute_name.c_str()).value(), true));
  }

  return result;
}

std::string XLast::RawSource() const {
  std::u16string xlast_src;

  // uint8_t -> char16_t
  xlast_src.resize(xlast_decompressed_xml_.size() / sizeof(char16_t));

  std::copy(xlast_decompressed_xml_.begin(), xlast_decompressed_xml_.end(),
            reinterpret_cast<uint8_t*>(xlast_src.data()));

  return xe::to_utf8(xlast_src);
}

std::optional<std::string> XLast::SerializeSourceToBase64(
    bool compressed) const {
  std::vector<uint8_t> xlast_src;

  if (compressed) {
    xlast_src = xlast_compressed_xml_;
  } else {
    const std::string raw_xlast_src = RawSource();
    xlast_src =
        std::vector<uint8_t>(raw_xlast_src.begin(), raw_xlast_src.end());
  }

  return Base64Encode(xlast_src);
}

std::optional<std::string> XLast::SerializeMatchmakingToBase64(
    bool compressed) const {
  std::string xpath =
      fmt::format("/XboxLiveSubmissionProject/GameConfigProject/Matchmaking");

  if (!HasXLast()) {
    return std::nullopt;
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return std::nullopt;
  }

  const pugi::xml_node src_root = parsed_xlast_->document_element();
  const pugi::xml_node src_game_config = node.node().parent();

  // Keep the original hierarchy so the same XPath resolves on the server.
  pugi::xml_document matchmaking_doc;

  const pugi::xml_encoding encoding =
      compressed ? pugi::encoding_utf16_le : pugi::encoding_utf8;

  pugi::xml_node declaration =
      matchmaking_doc.append_child(pugi::node_declaration);
  declaration.append_attribute("version") = "1.0";
  declaration.append_attribute("encoding") = compressed ? "UTF-16" : "UTF-8";
  declaration.append_attribute("standalone") = "no";

  pugi::xml_node root = matchmaking_doc.append_child(src_root.name());
  for (const pugi::xml_attribute& attribute : src_root.attributes()) {
    root.append_copy(attribute);
  }

  pugi::xml_node game_config = root.append_child(src_game_config.name());
  for (const pugi::xml_attribute& attribute : src_game_config.attributes()) {
    game_config.append_copy(attribute);
  }

  game_config.append_copy(node.node());

  std::ostringstream xml_stream;
  matchmaking_doc.save(xml_stream, "\t", pugi::format_default, encoding);

  const std::string xml = xml_stream.str();
  std::vector<uint8_t> matchmaking_src(xml.begin(), xml.end());

  if (compressed) {
    const auto compressed_src = GzipCompress(matchmaking_src);
    if (!compressed_src) {
      return std::nullopt;
    }

    matchmaking_src = compressed_src.value();
  }

  return Base64Encode(matchmaking_src);
}

std::optional<std::vector<uint8_t>> XLast::GzipCompress(
    const std::vector<uint8_t>& data) {
  if (data.empty()) {
    return std::nullopt;
  }

  zng_stream stream = {};
  stream.zalloc = Z_NULL;
  stream.zfree = Z_NULL;
  stream.opaque = Z_NULL;

  int ret = zng_deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED,
                             16 + MAX_WBITS,  // 16 + MAX_WBITS writes gzip
                             8, Z_DEFAULT_STRATEGY);
  if (ret != Z_OK) {
    XELOGE("XLast: Error during Zlib deflate stream init");
    return std::nullopt;
  }

  std::vector<uint8_t> compressed_data(
      zng_deflateBound(&stream, static_cast<unsigned long>(data.size())));

  stream.avail_in = static_cast<uint32_t>(data.size());
  stream.next_in = data.data();
  stream.avail_out = static_cast<uint32_t>(compressed_data.size());
  stream.next_out = compressed_data.data();

  ret = zng_deflate(&stream, Z_FINISH);
  const size_t compressed_size = stream.total_out;
  zng_deflateEnd(&stream);

  if (ret != Z_STREAM_END) {
    XELOGE("XLast: Error during XLast compression");
    return std::nullopt;
  }

  compressed_data.resize(compressed_size);

  return compressed_data;
}

std::optional<std::string> XLast::Base64Encode(
    const std::vector<uint8_t>& data) {
  const uint32_t size = static_cast<uint32_t>(data.size());

  if (size == 0) {
    return std::nullopt;
  }

  const uint32_t out_size = AV_BASE64_SIZE(size);
  std::vector<char> serialized_data(out_size);

  const char* out =
      av_base64_encode(serialized_data.data(), out_size, data.data(), size);

  if (!out) {
    return std::nullopt;
  }

  const std::string base64(serialized_data.data());

  return base64;
}

void XLast::Dump(std::filesystem::path file_path) const {
  if (!HasXLast()) {
    return;
  }

  if (std::filesystem::exists(file_path)) {
    return;
  }

  std::ofstream xlast_src_stream(file_path, std::ios::binary);

  if (xlast_src_stream.is_open()) {
    const std::string xlast_src = RawSource();

    xlast_src_stream.write(xlast_src.c_str(), xlast_src.size());
    xlast_src_stream.close();

    XELOGI("XLast source saved: {}", file_path.filename());
  }
}

std::string XLast::GetLocaleStringFromLanguage(XLanguage language) const {
  const auto value = language_mapping.find(language);
  if (value != language_mapping.cend()) {
    return value->second;
  }

  return language_mapping.at(XLanguage::kEnglish);
}

}  // namespace util
}  // namespace kernel
}  // namespace xe
