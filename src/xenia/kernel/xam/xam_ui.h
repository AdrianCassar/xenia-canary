/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_UI_H_
#define XENIA_KERNEL_XAM_XAM_UI_H_

#include "xenia/kernel/json/friend_presence_object_json.h"
#include "xenia/kernel/json/session_object_json.h"
#include "xenia/kernel/upnp.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/ui/netplay_manager_util.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"

namespace xe {
namespace kernel {
namespace xam {

class XamDialog : public xe::ui::ImGuiDialog {
 public:
  void set_close_callback(std::function<void()> close_callback) {
    close_callback_ = close_callback;
  }

 protected:
  XamDialog(xe::ui::ImGuiDrawer* imgui_drawer)
      : xe::ui::ImGuiDialog(imgui_drawer) {}

  virtual ~XamDialog() {};

  void OnClose() override {
    if (close_callback_) {
      close_callback_();
    }
  }

 private:
  std::function<void()> close_callback_ = nullptr;
};

// Gamerpic fallback: the gamertag's initial on a xuid-coloured tile.
void xeDrawProfileTile(ImDrawList* draw_list, ImVec2 position, float size,
                       uint64_t xuid, const std::string& gamertag);

bool xeDrawProfileContent(xe::ui::ImGuiDrawer* imgui_drawer,
                          const uint64_t xuid, const uint8_t user_index,
                          const X_XAMACCOUNTINFO* account,
                          const xe::ui::ImmediateTexture* profile_icon,
                          std::function<bool()> context_menu,
                          std::function<void()> on_profile_change,
                          uint64_t* selected_xuid);

bool xeDrawFriendsContent(
    xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
    ui::FriendsContentArgs& args,
    std::vector<FriendPresenceObjectJSON>* presences,
    std::map<uint64_t, std::shared_ptr<xe::ui::ImmediateTexture>>&
        immediate_gamerpics);

bool xeDrawFriendContent(xe::ui::ImGuiDrawer* imgui_drawer,
                         UserProfile* profile,
                         std::shared_ptr<xe::ui::ImmediateTexture> icon_texture,
                         FriendPresenceObjectJSON& presence,
                         uint64_t* selected_xuid_, uint64_t* removed_xuid_);

bool xeDrawAddFriend(xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
                     ui::AddFriendArgs& args);

bool xeDrawSessionsContent(
    xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
    ui::SessionsContentArgs& sessions_args,
    std::vector<std::unique_ptr<SessionObjectJSON>>* sessions);

bool xeDrawSessionContent(xe::ui::ImGuiDrawer* imgui_drawer,
                          UserProfile* profile,
                          std::unique_ptr<SessionObjectJSON>& session);

bool xeDrawMyDeletedProfiles(xe::ui::ImGuiDrawer* imgui_drawer,
                             ui::MyDeletedProfilesArgs& args,
                             std::map<uint64_t, std::string>* deleted_profiles);

void xeDrawUPnPAndPorts(xe::ui::ImGuiDrawer* imgui_drawer,
                        ui::UPnPAndPortsArgs& args, UPnP* upnp);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif
