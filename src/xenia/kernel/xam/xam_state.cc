/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xam_state.h"
#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/friends_util.h"
#include "xenia/kernel/util/guest_string_writer.h"
#include "xenia/kernel/xam/online_schema.h"
#include "xenia/kernel/xhttp/xhttp.h"
#include "xenia/kernel/xsession.h"

namespace xe {
namespace kernel {
namespace xam {

XamState::XamState(Emulator* emulator, KernelState* kernel_state)
    : kernel_state_(kernel_state) {
  app_manager_ = std::make_unique<AppManager>();

  auto content_root = emulator->content_root();
  if (!content_root.empty()) {
    content_root = std::filesystem::absolute(content_root);
  }
  content_manager_ =
      std::make_unique<ContentManager>(kernel_state, content_root);

  user_tracker_ = std::make_unique<UserTracker>();
  profile_manager_ = std::make_unique<ProfileManager>(
      kernel_state, content_manager_.get(), user_tracker_.get());
  friends_manager_ =
      std::make_unique<FriendsManager>(kernel_state, profile_manager_.get());
  achievement_manager_ = std::make_unique<AchievementManager>();
  presence_manager_ = std::make_unique<PresenceManager>(
      kernel_state, profile_manager_.get(), friends_manager_.get());

  LoadOnlineFriends();
  LoadOnlineSchema();
  LoadLanguageLocaleFallback();
  LoadLanguageTypefacePatch();
  LoadIptvServiceName();

  AppManager::RegisterApps(kernel_state, app_manager_.get());
}

void XamState::SetUIActive(bool active) {
  const bool was_active = ui_active_.exchange(active);

  if (active || !was_active) {
    return;
  }

  if (auto input_system = kernel_state_->emulator()->input_system()) {
    ui_input_filter_.OnUIClosed(input_system);
  }
}

void XamState::LoadOnlineSchema() {
  constexpr uint32_t schema_data_address = 0x80E00000;

  if (kernel_state_->memory()
          ->LookupHeap(0x80000000)
          ->AllocFixed(
              schema_data_address,
              sizeof(XONLINE_SCHEMA_DATA) + sizeof(OnlineSchemaData_v6_5),
              0x1000, kMemoryAllocationCommit,
              kMemoryProtectRead | kMemoryProtectWrite)) {
    online_schema_data_address = schema_data_address;

    XONLINE_SCHEMA_DATA* schema_ptr =
        kernel_state_->memory()->TranslateVirtual<XONLINE_SCHEMA_DATA*>(
            schema_data_address);

    std::memcpy(schema_ptr + 1, OnlineSchemaData_v6_5,
                sizeof(OnlineSchemaData_v6_5));

    schema_ptr->schema_ptr = kernel_state_->memory()->HostToGuestVirtual(
        std::to_address(schema_ptr + 1));
    schema_ptr->schema_size = sizeof(OnlineSchemaData_v6_5);
  }
}

void XamState::LoadLanguageLocaleFallback() {
  const std::array<std::u16string, 18> locale_data = {
      u"",      u"",      u"ja-JP", u"de-DE", u"fr-FR",  u"es-ES",
      u"it-IT", u"ko-KR", u"zh-TW", u"pt-BR", u"zh-CHS", u"pl-PL",
      u"ru-RU", u"sv-SE", u"tr-TR", u"nb-NO", u"nl-NL",  u"zh-CHS"};

  constexpr uint32_t array_start = 0x80D00000;

  if (kernel_state_->memory()
          ->LookupHeap(0x80000000)
          ->AllocFixed(array_start, 0xC8, 0x1000, kMemoryAllocationCommit,
                       kMemoryProtectRead | kMemoryProtectWrite)) {
    util::GuestStringWriter writer(
        kernel_state_->memory(),
        kernel_state_->memory()->TranslateVirtual<char16_t*>(array_start));

    for (size_t i = 1; i < locale_data.size(); i++) {
      language_fallback_address_[i] = writer.Write(locale_data[i]).address;
    }
  }
}

void XamState::LoadLanguageTypefacePatch() {
  const std::array<std::u16string, 7> patch_data = {
      u"",
      u"file://media:/XenonSCLatin.xttp2",
      u"file://media:/XenonCLatin.xttp2",
      u"file://media:/XenonJKLatin.xttp2",
      u"file://media:/XenonSCLatin.xttp1",
      u"file://media:/XenonCLatin.xttp1",
      u"file://media:/XenonJKLatin.xttp1"};

  constexpr uint32_t array_start = 0x80D10000;

  if (kernel_state_->memory()
          ->LookupHeap(0x80000000)
          ->AllocFixed(array_start, 0x168, 0x1000, kMemoryAllocationCommit,
                       kMemoryProtectRead | kMemoryProtectWrite)) {
    util::GuestStringWriter writer(
        kernel_state_->memory(),
        kernel_state_->memory()->TranslateVirtual<char16_t*>(array_start));

    for (size_t i = 1; i < patch_data.size(); i++) {
      language_type_face_patch_[i] = writer.Write(patch_data[i]).address;
    }
  }
}

uint32_t XamState::GetLanguageTypefacePatch(uint32_t language) const {
  // checks an out of bounds address to see if either a flag of 0x1000 or 0x2000
  // is set. If first then use xttp1, if other use xttp2, else just return empty
  // pointer. for now only usng xttp2
  uint32_t index = 0;
  if (language == 17) {  // kSChinese
    index = 1;
  } else if (language == 8) {  // kTChinese
    index = 2;
  } else {
    index = 3;
  }

  return language_type_face_patch_[index];
}

void XamState::LoadIptvServiceName() {
  constexpr uint32_t address = 0x80D20000;

  if (kernel_state_->memory()
          ->LookupHeap(0x80000000)
          ->AllocFixed(address, 0x78, 0x1000, kMemoryAllocationCommit,
                       kMemoryProtectRead | kMemoryProtectWrite)) {
    iptv_name_address_ = address;
  }
}

void XamState::LoadOnlineFriends() {
  for (uint32_t user_index = 0; user_index < XUserMaxUserCount; user_index++) {
    const auto profile = GetUserProfile(user_index);

    if (profile) {
      friends_manager_->AddFriends(profile->xuid(), ParseFriendsXUIDs());
    }
  }
}

UserProfile* XamState::GetUserProfile(uint32_t user_index) const {
  if (user_index >= XUserMaxUserCount && user_index < XUserIndexLatest) {
    return nullptr;
  }

  return profile_manager_->GetProfile(static_cast<uint8_t>(user_index));
}

UserProfile* XamState::GetUserProfile(uint64_t xuid) const {
  if (IsOnlineXUID(xuid)) {
    assert_always();
    XELOGI("{}: Using online XUID {:016X}", __func__, xuid);
  }

  return profile_manager_->GetProfile(xuid);
}

UserProfile* XamState::GetUserProfileLive(uint64_t xuid) const {
  return profile_manager_->GetProfileLive(xuid);
}

UserProfile* XamState::GetUserProfileAny(uint64_t xuid) const {
  return profile_manager_->GetProfileAny(xuid);
}

uint8_t XamState::GetUserIndexAssignedToProfileFromXUID(uint64_t xuid) const {
  const uint8_t user_index =
      profile_manager_->GetUserIndexAssignedToProfile(xuid);

  if (user_index != XUserIndexAny) {
    return user_index;
  }

  return profile_manager_->GetUserIndexAssignedToLiveProfile(xuid);
}

bool XamState::IsUserSignedIn(uint32_t user_index) const {
  return profile_manager_->GetProfile(static_cast<uint8_t>(user_index)) !=
         nullptr;
}

bool XamState::IsUserSignedIn(uint64_t xuid) const {
  return GetUserProfileAny(xuid) != nullptr;
}

void XamState::LoadSpaInfo(const SpaInfo* info) {
  if (!info) {
    return;
  }
  // Check if we have loaded SpaInfo already. If yes then check currently loaded
  // version.
  if (spa_info_) {
    // Trying to load spa with lower version, for whatever reason.
    if (*info <= *spa_info_) {
      return;
    }
  }

  spa_info_ = std::make_unique<SpaInfo>(*info);
  spa_info_->Load();
  user_tracker_->UpdateSpaInfo(spa_info_.get());
}

void XamState::StartPeriodicMaintenance() const {
  for (uint32_t user_index = 0; user_index < XUserMaxUserCount; user_index++) {
    const auto profile = GetUserProfile(user_index);

    if (profile) {
      user_tracker()->StartPeriodicMaintenance(profile->xuid());
    }
  }
}

void XamState::StopPeriodicMaintenance() const {
  for (uint32_t user_index = 0; user_index < XUserMaxUserCount; user_index++) {
    const auto profile = GetUserProfile(user_index);

    if (profile) {
      user_tracker()->StopPeriodicMaintenance(profile->xuid());
    }
  }
}

void XamState::OnTitleTerminated() const {
  std::vector<uint64_t> hosted_session_ids;

  for (const auto& session :
       kernel_state_->object_table()->GetObjectsByType<XSession>()) {
    if (session->IsCreated() && session->IsHost() &&
        session->IsXboxLiveSession() && !session->IsDeleted()) {
      hosted_session_ids.push_back(session->GetSessionID());
    }
  }

  kernel_state_->GetXboxLiveAPI()->DeleteSessionsAsync(hosted_session_ids);
  kernel_state_->GetXboxLiveAPI()->ResetTitleState();
  kernel_state_->GetXboxLiveAPI()->ClearHostRedirects();
  presence_manager()->Reset();

  xhttp::Reset();

  for (uint32_t user_index = 0; user_index < XUserMaxUserCount; user_index++) {
    const auto profile = GetUserProfile(user_index);

    if (!profile) {
      continue;
    }

    user_tracker()->CleanupOwnedSessions(profile->xuid());
    presence_manager()->ClearSubscriptions(profile->xuid());

    profile->SetSelfInvite({});

    const XSESSION_LOCAL_DETAILS empty_session_details = {};

    if (profile->GetDiscordInviteSessionDetails() != empty_session_details) {
      kernel_state_->emulator()->on_session_change(nullptr, 0, 0, 0);
      profile->SetDiscordInviteSessionDetails(empty_session_details);
    }
  }
}

void XamState::SetContentRegisterCallback(uint32_t callback) {
  content_register_callback = callback;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
