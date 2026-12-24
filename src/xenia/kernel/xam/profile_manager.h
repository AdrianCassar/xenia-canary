/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_PROFILE_MANAGER_H_
#define XENIA_KERNEL_XAM_PROFILE_MANAGER_H_

#include <bitset>
#include <random>
#include <string>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/string.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/net_utils.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
class KernelState;
}  // namespace kernel
}  // namespace xe

namespace xe {
namespace kernel {
namespace xam {
class UserTracker;
class ContentManager;
}  // namespace xam
}  // namespace kernel
}  // namespace xe

namespace xe {
namespace kernel {
namespace xam {
class FriendsManager;
}  // namespace xam
}  // namespace kernel
}  // namespace xe

namespace xe {
namespace kernel {
namespace xam {

inline const std::string kDashboardStringID =
    fmt::format("{:08X}", kDashboardID);

constexpr std::string_view kDefaultMountFormat = "User_{:016X}";

const static inline uint64_t GenerateXuid() {
  const std::vector<uint8_t> mac_array = GetConsoleMacAddress().to_array();

  std::random_device rd;
  std::mt19937_64 gen(rd());

  std::uniform_int_distribution<uint16_t> dis(
      0, std::numeric_limits<uint16_t>::max());

  uint64_t prefix = 0xE000ULL << 48;
  uint64_t random = static_cast<uint64_t>(dis(gen)) << 32;
  uint64_t mac_part = 0;

  mac_part |= static_cast<uint64_t>(mac_array[2]) << 24;
  mac_part |= static_cast<uint64_t>(mac_array[3]) << 16;
  mac_part |= static_cast<uint64_t>(mac_array[4]) << 8;
  mac_part |= mac_array[5];

  const uint64_t xuid = prefix | random | mac_part;

  return xuid;
}

class ProfileManager {
 public:
  static bool DecryptAccountFile(const uint8_t* data, X_XAMACCOUNTINFO* output,
                                 bool devkit = false);

  static void EncryptAccountFile(const X_XAMACCOUNTINFO* input, uint8_t* output,
                                 bool devkit = false);

  // Profile:
  //  - Account
  //  - GPDs (Dashboard, titles)

  // Loading Profile means load everything
  // Loading Account means load basic data
  ProfileManager(KernelState* kernel_state, ContentManager* content_manager,
                 UserTracker* user_tracker);

  ~ProfileManager() = default;

  bool CreateProfile(const std::string gamertag, bool autologin,
                     bool default_xuid = false, uint32_t reserved_flags = 0,
                     uint64_t* out_xuid = nullptr);
  bool CreateProfile(const X_XAMACCOUNTINFO* account_info, uint64_t xuid);

  bool DeleteProfile(const uint64_t xuid);

  bool ModifyAccount(const uint64_t xuid, X_XAMACCOUNTINFO& account,
                     std::function<bool(X_XAMACCOUNTINFO& account)> action);

  bool ConvertToXboxLiveEnabledProfile(const uint64_t xuid);

  bool ConvertToOfflineProfile(const uint64_t xuid);

  bool MountProfile(const uint64_t xuid, std::string mount_path = "");
  bool DismountProfile(const uint64_t xuid);
  bool DismountProfile(const std::string_view mount_path);

  void Login(const uint64_t xuid, const uint8_t user_index = XUserIndexAny,
             bool notify = true);
  void LogoutMultiple(const std::map<uint8_t, uint64_t>& profiles);

  void Logout(const uint8_t user_index, bool notify = true);
  void LoginMultiple(const std::map<uint8_t, uint64_t>& profiles);

  void BroadcastSignInChanged() const;

  bool LoadAccount(const uint64_t xuid);

  void ReloadProfiles();
  void ReloadProfile(const uint64_t xuid);

  UserProfile* GetProfileAny(const uint64_t xuid) const;
  UserProfile* GetProfile(const uint64_t xuid) const;
  UserProfile* GetProfile(const uint8_t user_index) const;
  UserProfile* GetProfileLive(const uint64_t xuid) const;
  uint8_t GetUserIndexAssignedToProfile(const uint64_t xuid) const;
  uint8_t GetUserIndexAssignedToLiveProfile(const uint64_t xuid_online) const;

  std::bitset<XUserMaxUserCount> GetUsedUserSlots() const;

  const std::map<uint64_t, X_XAMACCOUNTINFO>* GetAccounts() {
    return &accounts_;
  }
  const X_XAMACCOUNTINFO* GetAccount(const uint64_t xuid);

  std::vector<uint8_t> GetAccountIcon(const uint64_t xuid,
                                      const XTileType tile_type);

  uint32_t GetAccountCount() const {
    return static_cast<uint32_t>(accounts_.size());
  }
  bool IsAnyProfileSignedIn() const { return !logged_profiles_.empty(); }
  bool IsAnyProfileSlotFree() const {
    return logged_profiles_.size() < XUserMaxUserCount;
  }
  uint32_t SignedInProfilesCount() const {
    return static_cast<uint32_t>(logged_profiles_.size());
  }

  std::filesystem::path GetProfileContentPath(
      const uint64_t xuid, const uint32_t title_id = -1,
      const XContentType content_type = XContentType::kInvalid) const;

  bool UpdateAccount(const uint64_t xuid, const X_XAMACCOUNTINFO* account);

  static bool IsGamertagValid(const std::string gamertag);

  uint64_t GenerateXuidOnline() const {
    std::random_device rd;
    std::mt19937 gen(rd());

    return (0x9ULL << 48) + (gen() % (1 << 31));
  }

 private:
  void UpdateConfig(const uint64_t xuid, const uint8_t slot);
  bool CreateAccount(const uint64_t xuid, const std::string gamertag,
                     uint32_t reserved_flags);
  bool CreateAccount(const uint64_t xuid, const X_XAMACCOUNTINFO* account);
  void SetDefaultXboxLiveEnabledAccountSettings(
      X_XAMACCOUNTINFO& account) const;

  std::filesystem::path GetProfilePath(const uint64_t xuid) const;
  std::filesystem::path GetProfilePath(const std::string xuid) const;

  std::vector<uint64_t> FindProfiles() const;

  uint8_t FindFirstFreeProfileSlot() const;

  std::map<uint64_t, X_XAMACCOUNTINFO> accounts_;
  std::map<uint8_t, std::unique_ptr<UserProfile>> logged_profiles_;

  KernelState* kernel_state_;
  ContentManager* content_manager_;
  UserTracker* user_tracker_;
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_PROFILE_MANAGER_H_
