/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/ui/create_profile_ui.h"

#include <algorithm>

#include "xenia/emulator.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/ui/resources.h"

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

void CreateProfileUI::OnDraw(ImGuiIO& io) {
  if (!create_profile_args_.dialog_open) {
    ImGui::OpenPopup("Create Profile");
    create_profile_args_.dialog_open = true;
  }

  if (!xeDrawCreateProfile(imgui_drawer(), emulator_, create_profile_args_)) {
    Close();
  }
}

void CreateProfileUI::Initalize() {
  const auto gamerpic_key = GetDefaultGamerPictureKey();

  if (gamerpic_key.has_value()) {
    create_profile_args_.gamerpic_key = gamerpic_key;
    create_profile_args_.downloaded_gamerpics =
        kernel_state()->GetXboxLiveAPI()->DownloadCompleteGamerpic(
            gamerpic_key.value());
  }
}

std::optional<GamerPictureKey> CreateProfileUI::GetDefaultGamerPictureKey() {
  const auto default_picture_key = std::find_if(
      default_setting_values.cbegin(), default_setting_values.cend(),
      [](const UserSetting& setting) {
        return setting.get_setting_id() ==
               static_cast<uint32_t>(
                   UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY);
      });

  if (default_picture_key == default_setting_values.cend()) {
    return std::nullopt;
  }

  const UserSetting setting = *default_picture_key;

  const auto gamerpic_key = *reinterpret_cast<const GamerPictureKey*>(
      xe::to_utf8(std::get<std::u16string>(setting.get_host_data())).c_str());

  return gamerpic_key;
}

void CreateProfileFromArgs(Emulator* emulator, CreateProfileUIArgs& args) {
  auto profile_manager =
      emulator->kernel_state()->xam_state()->profile_manager();

  // The first profile is signed in automatically.
  const bool autologin = profile_manager->GetAccountCount() == 0;

  uint32_t reserved_flags = 0;

  if (args.live_enabled) {
    reserved_flags |= X_XAMACCOUNTINFO::AccountReservedFlags::kLiveEnabled;
  }

  uint64_t created_profile_xuid = 0;

  if (!profile_manager->CreateProfile(std::string(args.gamertag), autologin,
                                      args.migration, reserved_flags,
                                      &created_profile_xuid)) {
    return;
  }

  if (args.migration) {
    emulator->DataMigration(0xB13EBABEBABEBABE);
  }

  // Update gamerpic on profile creation.
  // If 4 profiles are signed in then we must sign out last profile in order
  // to update newly created profile gamerpic.
  uint64_t last_user_profile_xuid = 0;
  const uint8_t last_user_index = XUserMaxUserCount - 1;

  if (profile_manager->SignedInProfilesCount() == XUserMaxUserCount) {
    auto last_user_profile = profile_manager->GetProfile(last_user_index);

    last_user_profile_xuid = last_user_profile->xuid();

    profile_manager->Logout(last_user_index);
    last_user_profile = nullptr;
  }

  profile_manager->Login(created_profile_xuid);

  const auto created_user_profile =
      profile_manager->GetProfile(created_profile_xuid);

  UserSetting gamercard_region(UserSettingId::XPROFILE_GAMERCARD_REGION,
                               int32_t(created_user_profile->GetCountry()));

  kernel_state()->xam_state()->user_tracker()->UpsertSetting(
      created_user_profile->xuid(), kDashboardID, &gamercard_region);

  if (args.downloaded_gamerpics.valid() && args.gamerpic_key.has_value()) {
    const gamerpics_pair gamerpics = args.downloaded_gamerpics.get();
    const GamerPictureKey key = args.gamerpic_key.value();

    const auto user_tracker = kernel_state()->xam_state()->user_tracker();

    user_tracker->UpdateUserGamerpic(
        created_user_profile->xuid(), key.GetTitleId(), key.GetBigTileId(),
        key.GetSmallTileId(), gamerpics.first, gamerpics.second);

    if (!autologin) {
      const uint8_t created_user_index =
          emulator->kernel_state()
              ->xam_state()
              ->GetUserIndexAssignedToProfileFromXUID(created_profile_xuid);

      profile_manager->Logout(created_user_index);
    }
  }

  if (last_user_profile_xuid) {
    profile_manager->Login(last_user_profile_xuid);
  }
}

bool xeDrawCreateProfile(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                         CreateProfileUIArgs& args) {
  auto profile_manager =
      emulator->kernel_state()->xam_state()->profile_manager();

  if (!ImGui::BeginPopupModal("Create Profile", &args.dialog_open,
                              ImGuiWindowFlags_NoCollapse |
                                  ImGuiWindowFlags_AlwaysAutoResize |
                                  ImGuiWindowFlags_HorizontalScrollbar)) {
    return false;
  }

  if (args.downloaded_gamerpics.valid() &&
      args.downloaded_gamerpics.wait_for(0s) == std::future_status::ready) {
    const std::pair<std::vector<uint8_t>, std::vector<uint8_t>> gamerpics =
        args.downloaded_gamerpics.get();

    args.big_gamerpic_texture = imgui_drawer->LoadImGuiIcon(gamerpics.first);
  }

  ImTextureID gamerpic =
      reinterpret_cast<ImTextureID>(imgui_drawer->GetLoadingTileIcon());

  if (args.big_gamerpic_texture) {
    gamerpic = reinterpret_cast<ImTextureID>(args.big_gamerpic_texture.get());
  }

  ImGui::Image(gamerpic, xe::ui::default_image_icon_size);

  ImGui::SameLine();

  ImGui::BeginGroup();

  if (ImGui::IsWindowAppearing()) {
    ImGui::SetKeyboardFocusHere();
  }

  const ImGuiStyle& style = ImGui::GetStyle();
  const float content_width = std::max(260.0f, ImGui::GetFontSize() * 16.0f);
  const float row_width =
      xe::ui::default_image_icon_size.x + style.ItemSpacing.x + content_width;
  const ImVec2 half_width_button =
      ImVec2((row_width - style.ItemSpacing.x) * 0.5f, 0.0f);

  ImGui::TextUnformatted("Gamertag");

  ImGui::SetNextItemWidth(content_width);
  const bool enter_pressed = ImGui::InputTextWithHint(
      "##Gamertag", "Enter a gamertag", args.gamertag, sizeof(args.gamertag),
      ImGuiInputTextFlags_EnterReturnsTrue);

  if (ImGui::IsItemEdited() || enter_pressed) {
    args.valid_gamertag =
        profile_manager->IsGamertagValid(std::string(args.gamertag));
  }

  const bool show_error = args.gamertag[0] != '\0' && !args.valid_gamertag;
  const ImVec4 hint_color = show_error ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f)
                                       : style.Colors[ImGuiCol_TextDisabled];

  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + content_width);
  ImGui::TextColored(hint_color, "%s",
                     "Up to 15 letters, numbers and single spaces, "
                     "starting with a letter.");
  ImGui::PopTextWrapPos();

  ImGui::Checkbox("Xbox Live Enabled", &args.live_enabled);

  ImGui::EndGroup();

  ImGui::Spacing();

  ImGui::BeginDisabled(!args.valid_gamertag);
  const bool create_pressed = ImGui::Button("Create", half_width_button) ||
                              (enter_pressed && args.valid_gamertag);
  ImGui::EndDisabled();
  ImGui::SameLine();
  const bool cancel_pressed = ImGui::Button("Cancel", half_width_button);

  if (create_pressed) {
    CreateProfileFromArgs(emulator, args);
  }

  if (create_pressed || cancel_pressed) {
    std::ranges::fill(args.gamertag, '\0');
    args.valid_gamertag = false;
    ImGui::CloseCurrentPopup();
  }

  ImGui::EndPopup();

  return true;
}

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe
