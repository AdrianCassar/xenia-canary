/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <ranges>

#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/emulator.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/xsession.h"
#include "xenia/ui/imgui_host_notification.h"

DECLARE_bool(upnp);

namespace xe {
namespace kernel {

XSession::XSession(KernelState* kernel_state)
    : XObject(kernel_state, Type::Session) {
  session_id_ = -1;
  owner_xuid_ = 0;
  local_details_.UserIndexHost = XUserIndexNone;
  local_details_.GameType = X_CONTEXT_GAME_TYPE_STANDARD;
}

X_STATUS XSession::Initialize() {
  auto native_object = CreateNative(sizeof(X_KSESSION));
  if (!native_object) {
    return X_STATUS_NO_MEMORY;
  }

  auto guest_object = reinterpret_cast<X_KSESSION*>(native_object);
  guest_object->handle = handle();
  // Based on what is in XAM it seems like size of this object is only 4 bytes.
  return X_STATUS_SUCCESS;
}

X_RESULT XSession::CreateSession(uint32_t user_index, uint8_t public_slots,
                                 uint8_t private_slots, uint32_t flags,
                                 uint32_t session_info_ptr,
                                 uint32_t nonce_ptr) {
  if (IsCreated()) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  const xam::UserProfile* user_profile =
      kernel_state_->xam_state()->GetUserProfile(user_index);
  if (!user_profile) {
    return X_E_NOTFOUND;
  }

  owner_xuid_ = user_profile->xuid();

  const auto user_tracker = kernel_state()->xam_state()->user_tracker();

  // Mutually exclusive
  if (flags & JOIN_VIA_PRESENCE_DISABLED &&
      flags & JOIN_VIA_PRESENCE_FRIENDS_ONLY) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // ARBITRATION requires stats and peer network flags to be set.
  if (flags & ARBITRATION && !(flags & STATS || flags & PEER_NETWORK)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // Session type is ranked but ARBITRATION flag isn't set
  if (user_tracker->GetGameTypeValue(user_profile->xuid()) ==
          X_CONTEXT_GAME_TYPE_RANKED &&
      !(flags & ARBITRATION)) {
    return X_ONLINE_E_SESSION_REQUIRES_ARBITRATION;
  }

  // Set early so utility functions can check flags
  local_details_.Flags = flags;

  // Peggle
  // If a session requires online features but we're offline then we must fail.
  // e.g. Trying to create a SINGLEPLAYER_WITH_STATS session while not connected
  // to live.
  if (RequiresLiveLogon(static_cast<SessionFlags>(flags)) &&
      !user_profile->IsSignedInToLive()) {
    return X_ONLINE_E_SESSION_NOT_LOGGED_ON;
  }

  // Check we have privileges to create sessions.
  if (flags & PEER_NETWORK && IsXboxLiveSession()) {
    bool is_granted = false;

    const X_RESULT result = user_tracker->CheckUserPrivilege(
        user_index, xam::XPRIVILEGE_MULTIPLAYER_SESSIONS, is_granted);

    if (result != X_ERROR_SUCCESS || !is_granted) {
      return X_ONLINE_E_SESSION_INSUFFICIENT_PRIVILEGES;
    }
  }

  // Hosting a system link session registers its key with XNet.
  if (HasSessionFlag(static_cast<SessionFlags>(flags), HOST) &&
      IsSystemlinkSession() && !xam::IsXNetInitialized()) {
    return X_ONLINE_E_SESSION_REGISTER_KEY_FAILED;
  }

  user_tracker->AddDefaultProperties();

  XSESSION_INFO* SessionInfo_ptr =
      kernel_state_->memory()->TranslateVirtual<XSESSION_INFO*>(
          session_info_ptr);

  PrintSessionType((SessionFlags)flags);

  xe::be<uint64_t>* Nonce_ptr =
      kernel_state_->memory()->TranslateVirtual<xe::be<uint64_t>*>(nonce_ptr);

  // A backend session isn't needed to POST stats, these flags don't create one:
  // - STATS: CSGO, pre round
  // - HOST | STATS: Minecraft and Portal 2
  // - SINGLEPLAYER_WITH_STATS: Hexic
  // - PRESENCE | STATS | INVITES_DISABLED | JOIN_VIA_PRESENCE_DISABLED:
  //   Frogger and TRON
  //
  // Sessions with neither HOST nor PEER_NETWORK are local only, they have no ID
  // or key. The session info and nonce passed in are left untouched.
  //
  // PRESENCE doesn't create another session, joining a session with it sets the
  // session ID in the user's presence.

  // Jetpac Refuelled expects offline session creation by specifying 0 (a
  // session without Xbox Live features) to succeed while offline for local
  // multiplayer.
  //
  // Peggle expects SINGLEPLAYER_WITH_STATS session creation failure while
  // offline.

  if (IsLocalOnlySession()) {
    XELOGI("Creating local only session");

    session_id_ = 0;
    local_details_.sessionInfo = {};
  } else {
    GenerateIdentityExchangeKey(&SessionInfo_ptr->keyExchangeKey);

    if (HasSessionFlag(static_cast<SessionFlags>(flags), HOST)) {
      CreateHostSession(SessionInfo_ptr, Nonce_ptr, user_index, public_slots,
                        private_slots, flags);
    } else {
      JoinExistingSession(SessionInfo_ptr);
    }

    local_details_.sessionInfo = *SessionInfo_ptr;
  }

  local_details_.GameType =
      user_tracker->GetGameTypeValue(user_profile->xuid());
  local_details_.GameMode =
      user_tracker->GetGameModeValue(user_profile->xuid());
  local_details_.MaxPublicSlots = public_slots;
  local_details_.MaxPrivateSlots = private_slots;
  local_details_.AvailablePublicSlots = public_slots;
  local_details_.AvailablePrivateSlots = private_slots;
  local_details_.ActualMemberCount = 0;
  local_details_.ReturnedMemberCount = 0;
  local_details_.eState = XSESSION_STATE::LOBBY;
  local_details_.xnkidArbitration = XNKID{};
  local_details_.SessionMembers_ptr = 0;

  state_ |= STATE_FLAGS_CREATED;

  user_tracker->AddOwnedSession(user_profile->xuid(), handle());

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::CreateHostSession(XSESSION_INFO* session_info,
                                     xe::be<uint64_t>* nonce_ptr,
                                     uint8_t user_index, uint8_t public_slots,
                                     uint8_t private_slots, uint32_t flags) {
  state_ |= STATE_FLAGS_HOST;

  local_details_.UserIndexHost = user_index;

  std::random_device rd;
  std::uniform_int_distribution<uint64_t> dist(0, -1);
  *nonce_ptr = dist(rd);
  local_details_.Nonce = *nonce_ptr;

  if (!cvars::upnp) {
    XELOGI("Hosting while UPnP is disabled!");
  }

  XGI_SESSION_CREATE session_data = {};
  session_data.user_index = user_index;
  session_data.num_slots_public = public_slots;
  session_data.num_slots_private = private_slots;
  session_data.flags = flags;

  const uint64_t systemlink_id =
      kernel_state()->GetXboxLiveAPI()->GetSystemlinkID();

  if (IsSystemlinkSession()) {
    XELOGI("Creating systemlink session");

    // If XNetRegisterKey did not register key then we must register it here
    if (systemlink_id) {
      session_id_ = systemlink_id;
    } else {
      session_id_ = GenerateSessionId(XNKID_SYSTEM_LINK);
      kernel_state()->GetXboxLiveAPI()->SetSystemlinkID(session_id_);
    }
  } else if (IsBackendHost()) {
    XELOGI("Creating xbox live session");
    session_id_ = GenerateSessionId(XNKID_ONLINE_PEER);

    NotifySessionCreationWarning(user_index);

    kernel_state()->GetXboxLiveAPI()->XSessionCreate(session_id_,
                                                     &session_data);
  } else {
    XELOGI("Creating stats session");
    session_id_ = GenerateSessionId(XNKID_SYSTEM_LINK);
  }

  XELOGI("Created session {:016X}", session_id_);

  IsValidXNKID(session_id_);

  Uint64toXNKID(session_id_, &session_info->sessionID);
  XLiveAPI::IpGetConsoleXnAddr(&session_info->hostAddress);

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::JoinExistingSession(XSESSION_INFO* session_info) {
  session_id_ = XNKIDtoUint64(&session_info->sessionID);
  XELOGI("Joining session {:016X}", session_id_);

  IsValidXNKID(session_id_);

  if (kernel::IsSystemlink(session_id_)) {
    XELOGI("Joining systemlink session");
    return X_ERROR_SUCCESS;
  } else if (kernel::IsOnlinePeer(session_id_)) {
    XELOGI("Joining xbox live session");
  } else {
    XELOGI("Joining unknown session type!");
    assert_always();
  }

  const auto session =
      kernel_state()->GetXboxLiveAPI()->XSessionGet(session_id_);

  // Begin XNetRegisterKey?

  if (!session.HostAddress().empty()) {
    XLiveAPI::GetXnAddrFromSessionObject(session, &session_info->hostAddress);
  }

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::DeleteSession(XGI_SESSION_STATE* state) {
  // Begin XNetUnregisterKey?

  if (!IsCreated()) {
    return X_E_INVALIDARG;
  }

  if (IsDeleted()) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  state_ |= STATE_FLAGS_DELETED;

  if (IsBackendHost()) {
    kernel_state()->GetXboxLiveAPI()->DeleteSession(session_id_);
  }

  kernel_state()->xam_state()->user_tracker()->RemoveOwnedSession(
      GetOwnerXUID(), handle());

  session_id_ = -1;

  // Multiple sessions cause issues
  // XLiveAPI::systemlink_id = session_id_;

  local_details_.eState = XSESSION_STATE::DELETED;
  // local_details_.sessionInfo.sessionID = XNKID{};
  return X_ERROR_SUCCESS;
}

// A member can be added by either local or remote, typically local members
// are joined via local but are often joined via remote - they're equivalent.
//
// If there are no private slots available then the member will occupy a
// public slot instead.
//
// TODO(Adrian):
// Add player to recent player list.
X_RESULT XSession::JoinSession(XGI_SESSION_MANAGE* data) {
  const bool has_xuids = data->xuid_array_ptr != 0;
  const bool has_indices = data->indices_array_ptr != 0;
  if (!data->array_count || has_xuids == has_indices ||
      (has_indices && data->array_count > XUserMaxUserCount)) {
    return X_E_INVALIDARG;
  }

  if (IsDeleted()) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  // Joining a started session is only allowed when join in progress is.
  if (IsJoinInProgressBlocked()) {
    return X_ONLINE_E_SESSION_FULL;
  }

  const bool join_local = data->xuid_array_ptr == 0;

  std::string join_type =
      join_local ? "XGISessionJoinLocal" : "XGISessionJoinRemote";

  XELOGI("{}({:08X}, {}, {:08X}, {:08X}, {:08X})", join_type,
         data->obj_ptr.get(), data->array_count.get(),
         data->xuid_array_ptr.get(), data->indices_array_ptr.get(),
         data->private_slots_array_ptr.get());

  std::unordered_map<uint64_t, bool> members{};

  const auto xuid_array =
      kernel_state_->memory()->TranslateVirtual<xe::be<uint64_t>*>(
          data->xuid_array_ptr);

  const auto indices_array =
      kernel_state_->memory()->TranslateVirtual<xe::be<uint32_t>*>(
          data->indices_array_ptr);

  const auto private_slots_array =
      kernel_state_->memory()->TranslateVirtual<xe::be<uint32_t>*>(
          data->private_slots_array_ptr);

  for (uint32_t i = 0; i < data->array_count; i++) {
    XSESSION_MEMBER member = {};
    bool is_local_member = join_local;

    // Members are keyed by the XUID the title joined them with.
    uint64_t member_xuid = 0;

    if (join_local) {
      const uint32_t user_index = static_cast<uint32_t>(indices_array[i]);

      if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
        return X_E_NOTFOUND;
      }

      const auto user_profile =
          kernel_state()->xam_state()->GetUserProfile(user_index);
      const xe::be<uint64_t> xuid_online = user_profile->GetLogonXUID();

      assert_true(IsValidXUID(xuid_online));

      if (local_members_.contains(xuid_online) ||
          remote_members_.contains(xuid_online)) {
        return X_ERROR_SUCCESS;
      }

      member_xuid = xuid_online;
      // A profile that isn't signed in to Live has no online XUID.
      member.OnlineXUID =
          user_profile->IsSignedInToLive() ? xuid_online.get() : 0;
      member.UserIndex = user_index;
    } else {
      // Remote XUIDs are title provided and may not be valid XUIDs.
      // 4156091D in system link joins local players remotely with an XUID
      // derived from their lowercase gamertag.

      member_xuid = xuid_array[i];

      uint8_t user_index =
          kernel_state()->xam_state()->GetUserIndexAssignedToProfileFromXUID(
              member_xuid);

      if (user_index == XUserIndexAny) {
        user_index = XUserIndexNone;
      }

      is_local_member = user_index != XUserIndexNone;

      // Offline XUIDs cannot join sessions that use Live features and guests
      // cannot join ranked sessions.
      constexpr uint32_t live_flags =
          PRESENCE | STATS | MATCHMAKING | ARBITRATION;
      const bool is_guest = IsGuestXUID(member_xuid);
      if (!IsOnlineXUID(member_xuid) && !is_guest &&
          local_details_.Flags & live_flags) {
        return X_ONLINE_E_SESSION_JOIN_ILLEGAL;
      }

      if (is_guest && local_details_.GameType == X_CONTEXT_GAME_TYPE_RANKED) {
        return X_ONLINE_E_SESSION_JOIN_ILLEGAL;
      }

      if (remote_members_.contains(member_xuid) ||
          local_members_.contains(member_xuid)) {
        return X_ERROR_SUCCESS;
      }

      if (is_local_member) {
        member.OnlineXUID =
            kernel_state()
                ->xam_state()
                ->GetUserProfile(static_cast<uint32_t>(user_index))
                ->GetLogonXUID();
      } else if (IsOnlineXUID(member_xuid) || IsGuestXUID(member_xuid)) {
        member.OnlineXUID = member_xuid;
      }

      member.UserIndex = user_index;
    }

    const bool is_private = private_slots_array[i];

    if (is_private && local_details_.AvailablePrivateSlots > 0) {
      member.SetPrivate();

      local_details_.AvailablePrivateSlots =
          std::max<int32_t>(0, local_details_.AvailablePrivateSlots - 1);
    } else {
      local_details_.AvailablePublicSlots =
          std::max<int32_t>(0, local_details_.AvailablePublicSlots - 1);
    }

    XELOGI("XUID: {:016X} - Occupying {} slot", member_xuid,
           member.IsPrivate() ? "private" : "public");

    members[member_xuid] = member.IsPrivate();

    if (is_local_member) {
      local_members_.emplace(member_xuid, member);
    } else {
      remote_members_.emplace(member_xuid, member);
    }
  }

  local_details_.ActualMemberCount = GetMembersCount();
  local_details_.ReturnedMemberCount = GetMembersCount();

  // 55530816 fails the join if it is still pending on its next network tick.
  const uint64_t session_id = session_id_;
  const auto xbox_live_api = kernel_state()->GetXboxLiveAPI();

  if (!members.empty() && IsBackendHost()) {
    kernel_state()->Dispatch([xbox_live_api, session_id, members]() {
      xbox_live_api->SessionJoinRemote(session_id, members);
    });
  } else if (!members.empty() && local_details_.Flags & PEER_NETWORK) {
    // To improve XNetInAddrToXnAddr stability each members session id
    // must match host. This is a workaround and should be fixed properly.
    //
    // 545107D1 will fail to join sessions if session id doesn't match.

    const auto keys = std::views::keys(members);
    std::set<uint64_t> xuids{keys.begin(), keys.end()};

    kernel_state()->Dispatch([xbox_live_api, session_id, xuids]() {
      xbox_live_api->SessionPreJoin(session_id, xuids);
    });
  }

  // XamUserAddRecentPlayer -> XPresenceSubscribe

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::LeaveSession(XGI_SESSION_MANAGE* data) {
  const bool has_xuids = data->xuid_array_ptr != 0;
  const bool has_indices = data->indices_array_ptr != 0;
  if (!data->array_count || has_xuids == has_indices ||
      (has_indices && data->array_count > XUserMaxUserCount)) {
    return X_E_INVALIDARG;
  }

  if (IsDeleted()) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  const bool leave_local = data->xuid_array_ptr == 0;

  std::string leave_type =
      leave_local ? "XGISessionLeaveLocal" : "XGISessionLeaveRemote";

  XELOGI("{}({:08X}, {}, {:08X}, {:08X})", leave_type, data->obj_ptr.get(),
         data->array_count.get(), data->xuid_array_ptr.get(),
         data->indices_array_ptr.get());

  // Server already knows slots types from joining so we only need to send
  // xuids.
  std::vector<xe::be<uint64_t>> xuids{};

  auto xuid_array =
      kernel_state_->memory()->TranslateVirtual<xe::be<uint64_t>*>(
          data->xuid_array_ptr);

  auto indices_array =
      kernel_state_->memory()->TranslateVirtual<xe::be<uint32_t>*>(
          data->indices_array_ptr);

  bool is_arbitrated = HasSessionFlag(
      static_cast<SessionFlags>((uint32_t)local_details_.Flags), ARBITRATION);

  const auto profile_manager = kernel_state()->xam_state()->profile_manager();

  for (uint32_t i = 0; i < data->array_count; i++) {
    XSESSION_MEMBER* member = nullptr;
    bool is_local_member = leave_local;
    uint64_t member_xuid = 0;

    if (leave_local) {
      const uint32_t user_index = static_cast<uint32_t>(indices_array[i]);

      if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
        return X_ONLINE_E_SESSION_NOT_LOGGED_ON;
      }

      const auto user_profile =
          kernel_state()->xam_state()->GetUserProfile(user_index);
      member_xuid = user_profile->GetLogonXUID();

      assert_true(IsValidXUID(member_xuid));

      if (!local_members_.contains(member_xuid)) {
        return X_ERROR_SUCCESS;
      }

      member = &local_members_[member_xuid];
    } else {
      // XUID may be title derived, see JoinSession.
      member_xuid = xuid_array[i];

      if (local_members_.contains(member_xuid)) {
        is_local_member = true;
        member = &local_members_[member_xuid];
      } else if (remote_members_.contains(member_xuid)) {
        member = &remote_members_[member_xuid];
      } else {
        return X_ERROR_SUCCESS;
      }
    }

    if (member->IsPrivate()) {
      // Removing a private member but all members are removed
      assert_false(local_details_.AvailablePrivateSlots ==
                   local_details_.MaxPrivateSlots);

      local_details_.AvailablePrivateSlots =
          std::min<int32_t>(local_details_.MaxPrivateSlots,
                            local_details_.AvailablePrivateSlots + 1);
    } else {
      // Removing a public member but all members are removed
      assert_false(local_details_.AvailablePublicSlots ==
                   local_details_.MaxPublicSlots);

      local_details_.AvailablePublicSlots =
          std::min<int32_t>(local_details_.MaxPublicSlots,
                            local_details_.AvailablePublicSlots + 1);
    }

    // Keep arbitrated session members for stats reporting
    if (is_arbitrated) {
      member->SetZombie();
    }

    if (!member->IsZombie()) {
      bool removed = false;

      XELOGI("XUID: {:016X} - Leaving {} slot", member_xuid,
             member->IsPrivate() ? "private" : "public");

      if (is_local_member) {
        removed = local_members_.erase(member_xuid);
      } else {
        removed = remote_members_.erase(member_xuid);
      }

      assert_true(removed);

      if (removed) {
        xuids.push_back(member_xuid);
      }
    }
  }

  local_details_.ActualMemberCount = GetMembersCount();
  local_details_.ReturnedMemberCount = GetMembersCount();

  if (!xuids.empty() && IsBackendHost()) {
    const uint64_t session_id = session_id_;
    const auto xbox_live_api = kernel_state()->GetXboxLiveAPI();

    kernel_state()->Dispatch([xbox_live_api, session_id, xuids]() {
      xbox_live_api->SessionLeaveRemote(session_id, xuids);
    });
  }

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::ModifySession(XGI_SESSION_MODIFY* data) {
  XELOGI("Modifying session {:016X}", session_id_);

  const uint32_t flags = data->flags;
  const uint32_t old_flags = local_details_.Flags;

  constexpr uint32_t modifiers_mask =
      INVITES_DISABLED | JOIN_VIA_PRESENCE_DISABLED |
      JOIN_IN_PROGRESS_DISABLED | JOIN_VIA_PRESENCE_FRIENDS_ONLY;

  // Only the modifiers and arbitration can be changed.
  if ((flags ^ old_flags) & ~(modifiers_mask | ARBITRATION)) {
    return X_ONLINE_E_SESSION_INVALID_FLAGS;
  }

  if (IsDeleted()) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  X_RESULT result = X_ERROR_SUCCESS;
  bool changed = false;

  if (local_details_.GameType == X_CONTEXT_GAME_TYPE_RANKED) {
    // Ranked sessions cannot change any flags.
    if (flags != old_flags) {
      result = X_ONLINE_E_SESSION_INVALID_FLAGS;
    }
  } else {
    uint32_t changed_flags = flags ^ old_flags;

    // Arbitration can only be changed in the lobby.
    if (local_details_.eState.get() == XSESSION_STATE::LOBBY) {
      changed_flags &= ~ARBITRATION;
    }

    if (changed_flags & ~modifiers_mask) {
      result = X_ONLINE_E_SESSION_INVALID_FLAGS;
    } else if (flags != old_flags) {
      local_details_.Flags = flags;
      changed = true;
    }
  }

  if (XSUCCEEDED(result)) {
    const uint32_t used_private_slots =
        std::max<int32_t>(0, local_details_.MaxPrivateSlots -
                                 local_details_.AvailablePrivateSlots);
    const uint32_t used_public_slots = std::max<int32_t>(
        0, local_details_.MaxPublicSlots - local_details_.AvailablePublicSlots);

    // Flags stay modified when the slots are rejected.
    if (data->maxPrivateSlots < used_private_slots ||
        data->maxPublicSlots < used_public_slots) {
      result = X_ONLINE_E_SESSION_FULL;
    } else if (local_details_.MaxPrivateSlots != data->maxPrivateSlots ||
               local_details_.MaxPublicSlots != data->maxPublicSlots) {
      local_details_.MaxPrivateSlots = data->maxPrivateSlots;
      local_details_.MaxPublicSlots = data->maxPublicSlots;

      local_details_.AvailablePrivateSlots =
          data->maxPrivateSlots - used_private_slots;
      local_details_.AvailablePublicSlots =
          data->maxPublicSlots - used_public_slots;

      changed = true;
    }
  }

  if (!changed) {
    return result;
  }

  PrintSessionType(static_cast<SessionFlags>(local_details_.Flags.get()));
  PrintSessionDetails();

  if (IsBackendHost()) {
    XGI_SESSION_MODIFY modify = *data;
    modify.flags = local_details_.Flags;
    modify.maxPrivateSlots = local_details_.MaxPrivateSlots;
    modify.maxPublicSlots = local_details_.MaxPublicSlots;

    const uint64_t session_id = session_id_;
    const auto xbox_live_api = kernel_state()->GetXboxLiveAPI();

    kernel_state()->Dispatch([xbox_live_api, session_id, modify]() {
      xbox_live_api->SessionModify(session_id, modify);
    });
  }

  return result;
}

// Members are stored in the details buffer after the local details.
// Members that don't fit are left out, ActualMemberCount still counts them.
// Example with 2 members:
//
//        +----------------------------------+
// 0x00   | XSESSION_LOCAL_DETAILS           |
//        |   SessionMembers_ptr             |----+
//        +----------------------------------+    |
// 0x80   | XSESSION_MEMBER 0                <----+
//        +----------------------------------+
// 0x90   | XSESSION_MEMBER 1                |
//        +----------------------------------+
X_RESULT XSession::GetSessionDetails(XGI_SESSION_DETAILS* data) {
  // 4E4D085C checks ReturnedMemberCount when creating a session

  if (!IsCreated()) {
    return X_E_INVALIDARG;
  }

  if (!data->session_details_ptr || !data->details_buffer_size) {
    return X_E_INVALIDARG;
  }

  XSESSION_LOCAL_DETAILS* local_details_ptr =
      kernel_state_->memory()->TranslateVirtual<XSESSION_LOCAL_DETAILS*>(
          data->session_details_ptr);

  const uint32_t buffer_size =
      *kernel_state_->memory()->TranslateVirtual<xe::be<uint32_t>*>(
          data->details_buffer_size);

  if (buffer_size < sizeof(XSESSION_LOCAL_DETAILS)) {
    return X_E_INVALIDARG;
  }

  if (local_details_.eState.get() == XSESSION_STATE::LOBBY) {
    UpdateGameMode();
  }

  *local_details_ptr = local_details_;

  // Only matchmaking sessions that can still be joined report available slots.
  if (!(local_details_.Flags & MATCHMAKING) || IsDeleted() ||
      IsJoinInProgressBlocked()) {
    local_details_ptr->AvailablePublicSlots = 0;
    local_details_ptr->AvailablePrivateSlots = 0;
  }

  const uint32_t members_count =
      (buffer_size - sizeof(XSESSION_LOCAL_DETAILS)) / sizeof(XSESSION_MEMBER);

  XSESSION_MEMBER* members_ptr =
      reinterpret_cast<XSESSION_MEMBER*>(local_details_ptr + 1);

  local_details_ptr->SessionMembers_ptr =
      kernel_state()->memory()->HostToGuestVirtual(
          std::to_address(members_ptr));

  std::vector<XSESSION_MEMBER> all_members = {};

  std::ranges::transform(local_members_, std::back_inserter(all_members),
                         &std::pair<const uint64_t, XSESSION_MEMBER>::second);

  std::ranges::transform(remote_members_, std::back_inserter(all_members),
                         &std::pair<const uint64_t, XSESSION_MEMBER>::second);

  const auto members = all_members | std::views::take(std::min<size_t>(
                                         members_count, all_members.size()));

  uint32_t returned_members = 0;

  for (const auto& member : members) {
    members_ptr[returned_members] = member;
    returned_members++;
  }

  local_details_ptr->ActualMemberCount =
      static_cast<uint32_t>(all_members.size());
  local_details_ptr->ReturnedMemberCount = returned_members;

  PrintSessionDetails();

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::MigrateHost(XGI_SESSION_MIGRATE* data) {
  if (IsDeleted()) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  auto SessionInfo_ptr =
      kernel_state_->memory()->TranslateVirtual<XSESSION_INFO*>(
          data->session_info_ptr);

  if (data->user_index >= XUserMaxUserCount) {
    state_ &= ~STATE_FLAGS_HOST;
    local_details_.Flags = local_details_.Flags & ~HOST;
  } else {
    const auto profile =
        kernel_state()->xam_state()->GetUserProfile(data->user_index);

    if (!profile) {
      return X_E_INVALIDARG;
    }

    if (!profile->IsSignedInToLive()) {
      return X_ONLINE_E_SESSION_NOT_LOGGED_ON;
    }

    if (IsHost() && local_details_.UserIndexHost == data->user_index) {
      return X_ERROR_SUCCESS;
    }

    const auto upnp = kernel_state()->emulator()->GetUPnP();

    if (upnp && !upnp->IsActive()) {
      XELOGI("Migrating without UPnP");
    }

    const auto result =
        kernel_state()->GetXboxLiveAPI()->XSessionMigration(session_id_, data);

    if (!result->SessionID_UInt()) {
      XELOGI("Session Migration Failed");

      return X_ONLINE_E_SESSION_NOT_FOUND;
    }

    XELOGI("Session migration we are new host.");
    state_ |= STATE_FLAGS_HOST;
    local_details_.Flags = local_details_.Flags | HOST;

    memset(SessionInfo_ptr, 0, sizeof(XSESSION_INFO));

    Uint64toXNKID(result->SessionID_UInt(), &SessionInfo_ptr->sessionID);
    XLiveAPI::IpGetConsoleXnAddr(&SessionInfo_ptr->hostAddress);
    GenerateIdentityExchangeKey(&SessionInfo_ptr->keyExchangeKey);
  }

  // Update session id to migrated session id
  session_id_ = XNKIDtoUint64(&SessionInfo_ptr->sessionID);

  state_ |= STATE_FLAGS_MIGRATED;

  local_details_.UserIndexHost = data->user_index;
  local_details_.sessionInfo = *SessionInfo_ptr;
  local_details_.xnkidArbitration = local_details_.sessionInfo.sessionID;

  return X_ERROR_SUCCESS;
}

// Registrants and their XUIDs are stored in the results buffer.
// Example with 2 machines, the first with 2 users and the second with 1:
//
//        +----------------------------------+
// 0x00   | XSESSION_REGISTRATION_RESULTS    |
//        |   registrants_ptr                |----+
//        +----------------------------------+    |
// 0x08   | XSESSION_REGISTRANT 0            <----+
//        |   users_ptr                      |--------------+
//        +----------------------------------+              |
// 0x20   | XSESSION_REGISTRANT 1            |              |
//        |   users_ptr                      |---------+    |
//        +----------------------------------+         |    |
// 0x38   | XUID, XUID                       <---------|----+
//        +----------------------------------+         |
// 0x48   | XUID                             <---------+
//        +----------------------------------+
X_RESULT XSession::RegisterArbitration(XGI_SESSION_ARBITRATION* data) {
  if (local_details_.eState.get() != XSESSION_STATE::LOBBY &&
      local_details_.eState.get() != XSESSION_STATE::REGISTRATION) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  const auto result =
      kernel_state()->GetXboxLiveAPI()->XSessionArbitration(session_id_);

  const auto& machines = result->Machines();
  const uint32_t machines_count = static_cast<uint32_t>(machines.size());

  size_t required_size = sizeof(XSESSION_REGISTRATION_RESULTS) +
                         machines_count * sizeof(XSESSION_REGISTRANT);

  uint32_t users_ptr = data->results_ptr + static_cast<uint32_t>(required_size);

  for (const auto& machine : machines) {
    required_size += machine.xuids.size() * sizeof(uint64_t);
  }

  if (required_size > data->results_buffer_size) {
    XELOGW("{}: Results buffer of {} bytes is too small, {} required", __func__,
           data->results_buffer_size.get(), required_size);
    return X_ONLINE_E_SESSION_INSUFFICIENT_BUFFER;
  }

  XSESSION_REGISTRATION_RESULTS* results =
      kernel_state_->memory()->TranslateVirtual<XSESSION_REGISTRATION_RESULTS*>(
          data->results_ptr);

  results->registrants_count = machines_count;
  results->registrants_ptr =
      data->results_ptr +
      static_cast<uint32_t>(sizeof(XSESSION_REGISTRATION_RESULTS));

  XSESSION_REGISTRANT* registrants =
      reinterpret_cast<XSESSION_REGISTRANT*>(results + 1);

  for (uint32_t i = 0; i < machines_count; i++) {
    const auto& xuids = machines[i].xuids;
    const uint32_t users_count = static_cast<uint32_t>(xuids.size());

    registrants[i].machine_id = machines[i].machine_id;
    registrants[i].trustworthiness = 1;
    registrants[i].num_users = users_count;
    registrants[i].users_ptr = users_ptr;

    uint64_t* users_xuid_ptr =
        kernel_state_->memory()->TranslateVirtual<uint64_t*>(users_ptr);

    for (uint32_t j = 0; j < users_count; j++) {
      users_xuid_ptr[j] = xuids[j];
    }

    users_ptr += static_cast<uint32_t>(users_count * sizeof(uint64_t));
  }

  Uint64toXNKID(session_id_, &local_details_.xnkidArbitration);

  local_details_.eState = XSESSION_STATE::REGISTRATION;

  // Assert?
  // local_details_.Nonce = data->session_nonce;

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::ModifySkill(XGI_SESSION_MODIFYSKILL* data) {
  const auto xuid_array =
      kernel_state_->memory()->TranslateVirtual<xe::be<uint64_t>*>(
          data->xuid_array_ptr);

  const bool is_matchmaking_session = HasSessionFlag(
      static_cast<SessionFlags>((uint32_t)local_details_.Flags), MATCHMAKING);

  if (!is_matchmaking_session) {
    return X_ONLINE_E_SESSION_INVALID_FLAGS;
  }

  if (local_details_.eState.get() == XSESSION_STATE::LOBBY) {
    UpdateGameMode();
  }

  const uint32_t game_mode = local_details_.GameMode;
  const uint32_t game_type = local_details_.GameType;
  const uint32_t skill_view_id =
      xam::GetSkillLeaderboardId(game_type, game_mode);

  X_USER_STATS_SPEC spec = {};

  spec.view_id = skill_view_id;
  spec.num_column_ids = 2;
  spec.column_ids[0] = X_STATS_COLUMN_SKILL_MU;
  spec.column_ids[1] = X_STATS_COLUMN_SKILL_SIGMA;

  // XUserReadStats(0, data->array_count, data->xuid_array_ptr, 1, spec,
  //                results_size, results_ptr, nullptr);

  // TODO: Calculate aggregate skill from skill leaderboard results

  for (uint32_t i = 0; i < data->array_count; i++) {
    const uint64_t xuid = xuid_array[i];

    XELOGI("ModifySkill XUID: {:016X}", xuid);
  }

  return X_ERROR_SUCCESS;
}

bool XSession::ShouldReportStats() const {
  const bool is_arbitrated = HasSessionFlag(
      static_cast<SessionFlags>((uint32_t)local_details_.Flags), ARBITRATION);

  // For now skip arbitration and only allow host to report ranked stats,
  // otherwise aggregated columns would be reported by every peer.
  return IsHost() || !is_arbitrated;
}

X_RESULT XSession::WriteStats(XGI_STATS_WRITE* data) {
  if (!HasSessionFlag(static_cast<SessionFlags>((uint32_t)local_details_.Flags),
                      STATS)) {
    XELOGW("Session does not support stats.");
    return X_ONLINE_E_SESSION_INVALID_FLAGS;
  }

  if (local_details_.eState.get() != XSESSION_STATE::INGAME) {
    XELOGW("Writing stats outside of gameplay.");
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  if (!data->num_views) {
    XELOGW("No leaderboard stats to write.");
    return X_ERROR_SUCCESS;
  }

  const uint64_t xuid = data->xuid;

  if (!data->xuid) {
    // TODO: How does TrueSkill system overrides work?
    //
    // XPROPERTY_SESSION_SKILL_DRAW_PROBABILITY
    // XPROPERTY_SESSION_SKILL_BETA
    // XPROPERTY_SESSION_SKILL_TAU

    XELOGI("{}: TrueSkill System Overrides", __func__);
    assert_always();
    return X_ERROR_SUCCESS;
  }

  const bool is_arbitrated_session = HasSessionFlag(
      static_cast<SessionFlags>((uint32_t)local_details_.Flags), ARBITRATION);

  const XSESSION_VIEW_PROPERTIES* views_properties_ptr =
      kernel_state()->memory()->TranslateVirtual<XSESSION_VIEW_PROPERTIES*>(
          data->views_ptr);

  assert_false(data->num_views > X_STATS_MAX_VIEWS);

  const uint32_t view_properties_count =
      std::min<uint32_t>(data->num_views, X_STATS_MAX_VIEWS);

  const std::vector<XSESSION_VIEW_PROPERTIES> views_properties(
      views_properties_ptr, views_properties_ptr + view_properties_count);

  for (const auto& view : views_properties) {
    const uint32_t view_id = view.view_id;

    const auto game_info_db = emulator()->game_info_database();

    const auto spa_stats_view = game_info_db->GetStatsView(view_id);

    // TrueSkill leaderboards are not defined in SPA?
    // 41560834 includes invalid leaderboards?
    if (!IsTrueSkillViewID(view_id) && !spa_stats_view.has_value()) {
      XELOGI("{} invalid leaderboard view id {:08X}", __func__, view_id);
      return X_ONLINE_E_STAT_INVALID_TITLE_OR_LEADERBOARD;
    }

    if (spa_stats_view.has_value()) {
      const auto& stats_view = spa_stats_view.value();

      // If session attempts to write arbitrated leaderboards from a
      // non-arbitrated session, then XSessionWriteStats will fail.
      if (stats_view.view.arbitrated && !is_arbitrated_session) {
        XELOGI("{} requires session arbitration", __func__);
        return X_ONLINE_E_SESSION_REQUIRES_ARBITRATION;
      }
    }

    // Only assume a leaderboard is arbitrated if it's skilled and not found
    // in SPA.
    if (IsRankedTrueSkillViewID(view_id) && !is_arbitrated_session &&
        !spa_stats_view.has_value()) {
      XELOGI("{} requires session arbitration", __func__);
      return X_ONLINE_E_SESSION_REQUIRES_ARBITRATION;
    }

    const xam::XUSER_PROPERTY* properties_ptr =
        kernel_state()->memory()->TranslateVirtual<xam::XUSER_PROPERTY*>(
            view.properties_ptr);

    assert_false(view.properties_count > X_STATS_MAX_PROPERTIES_IN_VIEW);

    const uint32_t properties_count = std::min<uint32_t>(
        view.properties_count, X_STATS_MAX_PROPERTIES_IN_VIEW);

    const std::vector<xam::XUSER_PROPERTY> properties(
        properties_ptr, properties_ptr + properties_count);

    auto& cached_properties = cached_stats_properties_[view_id][xuid];

    for (const auto& property_info : properties) {
      const uint32_t property_id = property_info.property_id;

      const auto& stats_view_column =
          game_info_db->GetStatsViewColumn(view_id, property_id);

      // Trying to write column to leaderboard that doesn't contain this column.
      if (!stats_view_column.has_value()) {
        XELOGW("{}: View {:08X} does not contain property {:08X}", __func__,
               view_id, property_id);
        continue;
      }

      // XSessionWriteStats does not support WSTRING or BINARY.
      if (xam::UserData::requires_additional_data(property_id)) {
        XELOGW("{}: Unsupported property type for {:08X}", __func__,
               property_id);
        continue;
      }

      // 41560901 doesn't set property type therefore, derive it from the id.
      const uint8_t* data_ptr =
          reinterpret_cast<const uint8_t*>(&property_info.data.data);

      const uint32_t property_data_size =
          xam::UserData::get_valid_data_size(property_id, 0);

      const xam::Property property(property_id, property_data_size,
                                   const_cast<uint8_t*>(data_ptr));

      // Only the last write to a property is kept, aggregation is performed
      // by the backend once stats are flushed or the session ends.
      cached_properties[property_id] = property;
    }
  }

  return X_ERROR_SUCCESS;
}

// Flush cached leaderboard stats to the backend
X_RESULT XSession::FlushStats() {
  // There are no stats to flush.
  if (!HasSessionFlag(static_cast<SessionFlags>((uint32_t)local_details_.Flags),
                      STATS)) {
    XELOGW("Session does not support stats.");
    return X_ERROR_SUCCESS;
  }

  if (local_details_.eState.get() != XSESSION_STATE::INGAME) {
    XELOGW("Flushing stats outside of gameplay.");
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  if (!ShouldReportStats()) {
    return X_ERROR_SUCCESS;
  }

  const bool is_arbitrated = HasSessionFlag(
      static_cast<SessionFlags>((uint32_t)local_details_.Flags), ARBITRATION);

  view_properties_unordered_map stats_to_flush = {};

  for (const auto& [view_id, xuids] : cached_stats_properties_) {
    // Skilled leaderboards are only reported once the session ends.
    if (IsTrueSkillViewID(view_id)) {
      continue;
    }

    // Arbitrated leaderboards are only reported once the session ends.
    if (is_arbitrated) {
      const auto spa_stats_view =
          emulator()->game_info_database()->GetStatsView(view_id);

      if (spa_stats_view.has_value() && spa_stats_view->view.arbitrated) {
        continue;
      }
    }

    stats_to_flush[view_id] = xuids;
  }

  const bool flushed = kernel_state()->GetXboxLiveAPI()->SessionFlushStats(
      session_id_, stats_to_flush);

  // If flush is successful then remove flushed stats
  if (flushed) {
    for (const auto& [view_id, xuids] : stats_to_flush) {
      cached_stats_properties_.erase(view_id);
    }
  }

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::StartSession(XGI_SESSION_STATE* state) {
  const XSESSION_STATE session_state = local_details_.eState;

  if (session_state != XSESSION_STATE::LOBBY &&
      session_state != XSESSION_STATE::REGISTRATION) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  if (local_details_.Flags & STATS) {
    UpdateGameMode();
  }

  // Arbitrated sessions must be registered before they can start.
  if (HasSessionFlag(static_cast<SessionFlags>((uint32_t)local_details_.Flags),
                     ARBITRATION) &&
      session_state != XSESSION_STATE::REGISTRATION) {
    return X_ONLINE_E_SESSION_NOT_REGISTERED;
  }

  const auto profile = kernel_state()->xam_state()->GetUserProfile(owner_xuid_);

  if (!profile || (IsXboxLiveSession() && !profile->IsSignedInToLive())) {
    return X_ONLINE_E_SESSION_NOT_LOGGED_ON;
  }

  local_details_.eState = XSESSION_STATE::INGAME;

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::EndSession(XGI_SESSION_STATE* state) {
  if (local_details_.eState.get() != XSESSION_STATE::INGAME) {
    return X_ONLINE_E_SESSION_WRONG_STATE;
  }

  local_details_.eState = XSESSION_STATE::REPORTING;

  const bool stats_enabled = HasSessionFlag(
      static_cast<SessionFlags>((uint32_t)local_details_.Flags), STATS);

  if (!ShouldReportStats()) {
    cached_stats_properties_.clear();
  } else if (stats_enabled) {
    // Post the remaining cached stats
    const bool flushed = kernel_state()->GetXboxLiveAPI()->SessionFlushStats(
        session_id_, cached_stats_properties_);

    if (flushed) {
      cached_stats_properties_.clear();
    }
  }

  // Reset the session to the lobby once reporting is done, so it can be started
  // again.
  local_details_.eState = XSESSION_STATE::LOBBY;

  return X_ERROR_SUCCESS;
}

X_RESULT XSession::GetSessions(KernelState* kernel_state,
                               XGI_SESSION_SEARCH* search_data,
                               uint32_t num_users) {
  const auto profile =
      kernel_state->xam_state()->GetUserProfile(search_data->user_index);

  if (!profile || !profile->IsSignedInToLive()) {
    return X_ONLINE_E_SESSION_NOT_LOGGED_ON;
  }

  const auto sessions =
      kernel_state->GetXboxLiveAPI()->SessionSearch(search_data, num_users);

  const uint32_t session_count = std::min<int32_t>(
      search_data->num_results, static_cast<uint32_t>(sessions.size()));

  std::vector<XNKID> session_ids(session_count);

  for (uint32_t i = 0; i < session_count; i++) {
    Uint64toXNKID(sessions.at(i)->SessionID_UInt(), &session_ids[i]);
  }

  return GetSessionByIDs(kernel_state, session_ids.data(), session_count,
                         search_data->proc_index.get(),
                         search_data->search_results_ptr,
                         search_data->results_buffer_size);
}

X_RESULT XSession::GetWeightedSessions(
    KernelState* kernel_state,
    XGI_SESSION_SEARCH_WEIGHTED* weighted_search_data, uint32_t num_users) {
  XGI_SESSION_SEARCH search_data = {};

  search_data.proc_index = weighted_search_data->proc_index;
  search_data.user_index = weighted_search_data->user_index;
  search_data.num_results = weighted_search_data->num_results;
  search_data.num_props = weighted_search_data->num_props;
  search_data.num_ctx = weighted_search_data->num_ctx;
  search_data.props_ptr =
      weighted_search_data->non_weighted_search_properties_ptr;
  search_data.ctx_ptr = weighted_search_data->non_weighted_search_contexts_ptr;
  search_data.results_buffer_size = weighted_search_data->results_buffer_size;
  search_data.search_results_ptr = weighted_search_data->search_results_ptr;

  // TODO:
  // weighted_search_data->weighted_search_contexts_ptr;
  // weighted_search_data->weighted_search_properties_ptr;
  // weighted_search_data->num_weighted_properties;
  // weighted_search_data->num_weighted_contexts;

  return GetSessions(kernel_state, &search_data, num_users);
}

X_RESULT XSession::GetSessionByID(KernelState* kernel_state,
                                  XGI_SESSION_SEARCH_BYID* search_data) {
  if (search_data->user_index < 0 ||
      search_data->user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const uint32_t session_count = 1;

  return GetSessionByIDs(kernel_state, &search_data->session_id, session_count,
                         std::nullopt, search_data->search_results_ptr,
                         search_data->results_buffer_size);
}

X_RESULT XSession::GetSessionByIDs(KernelState* kernel_state,
                                   XGI_SESSION_SEARCH_BYIDS* search_data) {
  if (search_data->user_index < 0 ||
      search_data->user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (search_data->num_session_ids == 0 ||
      search_data->num_session_ids > 0x64) {
    return X_ERROR_INVALID_PARAMETER;
  }

  XNKID* session_ids_ptr = kernel_state->memory()->TranslateVirtual<XNKID*>(
      search_data->session_ids_ptr);

  return GetSessionByIDs(
      kernel_state, session_ids_ptr, search_data->num_session_ids, std::nullopt,
      search_data->search_results_ptr, search_data->results_buffer_size);
}

// Results, contexts, properties and string data are stored in the results
// buffer.
// Example with 2 sessions, the first with a string property:
//
//        +----------------------------------+
// 0x000  | XSESSION_SEARCHRESULT_HEADER     |
//        |   search_results_ptr             |----+
//        +----------------------------------+    |
// 0x008  | XSESSION_SEARCHRESULT 0          <----+
//        |   properties_ptr                 |---------+
//        |   contexts_ptr                   |----+    |
//        +----------------------------------+    |    |
// 0x064  | XSESSION_SEARCHRESULT 1          |    |    |
//        |   properties_ptr                 |----|----|---------+
//        |   contexts_ptr                   |----|----|----+    |
//        +----------------------------------+    |    |    |    |
// 0x0C0  | XUSER_CONTEXT * 2                <----+    |    |    |
//        +----------------------------------+         |    |    |
// 0x0D0  | XUSER_PROPERTY 0 (integer)       <---------+    |    |
//        +----------------------------------+              |    |
// 0x0E8  | XUSER_PROPERTY 1 (string)        |              |    |
//        |   unicode.ptr                    |----+         |    |
//        +----------------------------------+    |         |    |
// 0x100  | String data (14 bytes)           <----+         |    |
// 0x10E  | Padding to 4 bytes               |              |    |
//        +----------------------------------+              |    |
// 0x110  | XUSER_CONTEXT * 1                <--------------+    |
//        +----------------------------------+                   |
// 0x118  | XUSER_PROPERTY 0 (integer)       <-------------------+
//        +----------------------------------+
X_RESULT XSession::GetSessionByIDs(KernelState* kernel_state,
                                   XNKID* session_ids_ptr,
                                   uint32_t num_session_ids,
                                   std::optional<uint32_t> proc_index,
                                   uint32_t search_results_ptr,
                                   uint32_t results_buffer_size) {
  if (results_buffer_size < sizeof(XSESSION_SEARCHRESULT_HEADER)) {
    return X_ONLINE_E_SESSION_INSUFFICIENT_BUFFER;
  }

  auto* header =
      kernel_state->memory()->TranslateVirtual<XSESSION_SEARCHRESULT_HEADER*>(
          search_results_ptr);

  std::memset(header, 0, results_buffer_size);

  std::vector<SessionObjectJSON> sessions;

  for (uint32_t i = 0; i < num_session_ids; i++) {
    const uint64_t session_id = XNKIDtoUint64(&session_ids_ptr[i]);

    IsValidXNKID(session_id);

    const auto session =
        kernel_state->GetXboxLiveAPI()->XSessionGet(session_id);

    // Skip sessions which no longer exist.
    if (!session.HostAddress().empty()) {
      sessions.push_back(session);
    }
  }

  const uint32_t session_count = static_cast<uint32_t>(sessions.size());
  const uint32_t results_ptr =
      search_results_ptr +
      static_cast<uint32_t>(sizeof(XSESSION_SEARCHRESULT_HEADER));

  std::span<uint8_t> free_space(
      reinterpret_cast<uint8_t*>(header + 1),
      results_buffer_size - sizeof(XSESSION_SEARCHRESULT_HEADER));

  if (free_space.size() / sizeof(XSESSION_SEARCHRESULT) < session_count) {
    return X_ONLINE_E_SESSION_INSUFFICIENT_BUFFER;
  }

  auto* results = reinterpret_cast<XSESSION_SEARCHRESULT*>(header + 1);

  free_space =
      free_space.subspan(session_count * sizeof(XSESSION_SEARCHRESULT));

  for (uint32_t i = 0; i < session_count; i++) {
    FillSessionSearchResult(sessions[i], &results[i]);

    // Searches by ID don't return contexts or properties.
    if (!proc_index.has_value()) {
      continue;
    }

    const auto properties =
        kernel_state->GetXboxLiveAPI()->SessionPropertiesGet(
            sessions[i].SessionID_UInt(), proc_index.value());

    if (!WriteSearchResultProperties(kernel_state, properties, &free_space,
                                     &results[i])) {
      XELOGW("{}: Results buffer of {} bytes is too small", __func__,
             results_buffer_size);
      return X_ONLINE_E_SESSION_INSUFFICIENT_BUFFER;
    }
  }

  header->search_results_count = session_count;
  header->search_results_ptr = results_ptr;

  return X_ERROR_SUCCESS;
}

bool XSession::WriteSearchResultProperties(
    KernelState* kernel_state, const std::vector<xam::Property>& properties,
    std::span<uint8_t>* free_space, XSESSION_SEARCHRESULT* result) {
  uint32_t contexts_count = 0;
  uint32_t properties_count = 0;
  size_t extended_data_size = 0;

  for (const auto& property : properties) {
    if (property.IsContext()) {
      contexts_count++;
      continue;
    }

    properties_count++;

    if (property.requires_additional_data()) {
      extended_data_size += property.get_extended_data().size();
    }
  }

  const size_t contexts_size = contexts_count * sizeof(xam::XUSER_CONTEXT);
  const size_t properties_size = properties_count * sizeof(xam::XUSER_PROPERTY);
  const size_t required_size =
      contexts_size + properties_size + extended_data_size;

  if (required_size > free_space->size()) {
    return false;
  }

  if (!required_size) {
    return true;
  }

  uint8_t* data = free_space->data();

  auto* context_out = reinterpret_cast<xam::XUSER_CONTEXT*>(data);
  auto* property_out =
      reinterpret_cast<xam::XUSER_PROPERTY*>(data + contexts_size);
  uint32_t extended_data_ptr = kernel_state->memory()->HostToGuestVirtual(
      data + contexts_size + properties_size);

  if (contexts_count) {
    result->contexts_count = contexts_count;
    result->contexts_ptr =
        kernel_state->memory()->HostToGuestVirtual(context_out);
  }

  if (properties_count) {
    result->properties_count = properties_count;
    result->properties_ptr =
        kernel_state->memory()->HostToGuestVirtual(property_out);
  }

  for (const auto& property : properties) {
    if (property.IsContext()) {
      context_out->context_id = property.GetPropertyId().value;
      context_out->value = property.get_data()->data.u32;
      context_out++;
      continue;
    }

    if (property.requires_additional_data()) {
      // WriteToGuest copies the data to this address.
      property_out->data.data.binary.ptr = extended_data_ptr;
      extended_data_ptr +=
          static_cast<uint32_t>(property.get_extended_data().size());
    }

    property.WriteToGuest(property_out);
    property_out++;
  }

  // The next session's contexts must be 4 byte aligned.
  *free_space = free_space->subspan(
      std::min(xe::align(required_size, size_t(4)), free_space->size()));

  return true;
}

void XSession::FillSessionSearchResult(const SessionObjectJSON session,
                                       XSESSION_SEARCHRESULT* result) {
  result->filled_private_slots = session.FilledPrivateSlotsCount();
  result->filled_public_slots = session.FilledPublicSlotsCount();
  result->open_private_slots = session.OpenPrivateSlotsCount();
  result->open_public_slots = session.OpenPublicSlotsCount();

  Uint64toXNKID(session.SessionID_UInt(), &result->info.sessionID);

  XLiveAPI::GetXnAddrFromSessionObject(session, &result->info.hostAddress);

  GenerateIdentityExchangeKey(&result->info.keyExchangeKey);
}

bool XSession::IsPresenceEnabled() const {
  return local_details_.Flags & PRESENCE;
}

bool XSession::IsJoinViaPresenceEnabled() const {
  return !(local_details_.Flags & JOIN_VIA_PRESENCE_DISABLED);
}

bool XSession::IsJoinViaPresenceFriendsOnly() const {
  return local_details_.Flags & JOIN_VIA_PRESENCE_FRIENDS_ONLY;
}

bool XSession::IsJoinInProgressEnabled() const {
  return !(local_details_.Flags & JOIN_IN_PROGRESS_DISABLED);
}

bool XSession::IsInvitesEnabled() const {
  return !(local_details_.Flags & INVITES_DISABLED);
}

bool XSession::IsJoinInProgressBlocked() const {
  return local_details_.eState.get() == XSESSION_STATE::INGAME &&
         local_details_.Flags & (ARBITRATION | JOIN_IN_PROGRESS_DISABLED);
}

uint32_t XSession::GetGameMode() {
  if (local_details_.eState.get() == XSESSION_STATE::LOBBY) {
    UpdateGameMode();
  }

  return local_details_.GameMode;
}

void XSession::UpdateGameMode() {
  local_details_.GameMode =
      kernel_state()->xam_state()->user_tracker()->GetGameModeValue(
          owner_xuid_);
}

bool XSession::IsSessionStarted() const {
  return static_cast<uint32_t>(local_details_.eState.get()) &
         static_cast<uint32_t>(XSESSION_STATE::INGAME);
}

bool XSession::IsSessionEnded() const {
  return static_cast<uint32_t>(local_details_.eState.get()) &
         static_cast<uint32_t>(XSESSION_STATE::REPORTING);
}

void XSession::NotifySessionCreationWarning(uint32_t user_index) const {
  const xam::UserProfile* user_profile =
      kernel_state_->xam_state()->GetUserProfile(user_index);

  if (user_profile) {
    const uint8_t user_slot =
        kernel_state_->xam_state()
            ->profile_manager()
            ->GetUserIndexAssignedToProfile(user_profile->xuid());

    if (user_slot > 0) {
      const auto profile =
          kernel_state()->xam_state()->profile_manager()->GetProfile(
              uint8_t(0));

      std::string warning_msg =
          "Currently only profile slot 1 is allowed to host Xbox Live "
          "sessions!";

      if (profile) {
        warning_msg = fmt::format(
            "Currently only profile slot 1 (signed in as {}) is allowed to "
            "host Xbox Live sessions!",
            profile->name());
      }

      new xe::ui::HostNotificationWindow(
          kernel_state()->emulator()->imgui_drawer(),
          "Session Creation Warning!", warning_msg, 0, 9);
    }
  }
}

void XSession::PrintSessionDetails() {
  XELOGI(
      "\n***************** PrintSessionDetails *****************\n"
      "UserIndex: {}\n"
      "GameType: {}\n"
      "GameMode: {}\n"
      "eState: {}\n"
      "Nonce: {:016X}\n"
      "Flags: {:08X}\n"
      "MaxPrivateSlots: {}\n"
      "MaxPublicSlots: {}\n"
      "AvailablePrivateSlots: {}\n"
      "AvailablePublicSlots: {}\n"
      "ActualMemberCount: {}\n"
      "ReturnedMemberCount: {}\n"
      "xnkidArbitration: {:016X}\n",
      local_details_.UserIndexHost.get(),
      local_details_.GameType ? "Standard" : "Ranked",
      local_details_.GameMode.get(),
      static_cast<uint32_t>(local_details_.eState.get()),
      local_details_.Nonce.get(), local_details_.Flags.get(),
      local_details_.MaxPrivateSlots.get(), local_details_.MaxPublicSlots.get(),
      local_details_.AvailablePrivateSlots.get(),
      local_details_.AvailablePublicSlots.get(),
      local_details_.ActualMemberCount.get(),
      local_details_.ReturnedMemberCount.get(),
      local_details_.xnkidArbitration.as_uintBE64());

  uint32_t index = 0;

  for (const auto& [xuid, mamber] : local_members_) {
    XELOGI(
        "\n***************** LOCAL MEMBER {} *****************\n"
        "Online XUID: {:016X}\n"
        "UserIndex: {}\n"
        "Flags: {:08X}\n"
        "IsPrivate: {}\n",
        index++, mamber.OnlineXUID.get(), mamber.UserIndex.get(),
        mamber.Flags.get(), mamber.IsPrivate() ? "True" : "False");
  }

  index = 0;

  for (const auto& [xuid, mamber] : remote_members_) {
    XELOGI(
        "\n***************** REMOTE MEMBER {} *****************\n"
        "XUID: {:016X}\n"
        "Online XUID: {:016X}\n"
        "UserIndex: {}\n"
        "Flags: {:08X}\n"
        "IsPrivate: {}\n",
        index++, xuid, mamber.OnlineXUID.get(), mamber.UserIndex.get(),
        mamber.Flags.get(), mamber.IsPrivate() ? "True" : "False");
  }
}

void XSession::PrintSessionType(SessionFlags flags) {
  std::string session_description = "";

  if (!flags) {
    XELOGI("Session Flags Empty!");
    return;
  }

  const std::map<SessionFlags, std::string> basic = {
      {HOST, "Host"},
      {PRESENCE, "Presence"},
      {STATS, "Stats"},
      {MATCHMAKING, "Matchmaking"},
      {ARBITRATION, "Arbitration"},
      {PEER_NETWORK, "Peer Network"},
      {SOCIAL_MATCHMAKING_ALLOWED, "Social Matchmaking"},
      {INVITES_DISABLED, "No invites"},
      {JOIN_VIA_PRESENCE_DISABLED, "Presence Join Disabled"},
      {JOIN_IN_PROGRESS_DISABLED, "In-Progress Join Disabled"},
      {JOIN_VIA_PRESENCE_FRIENDS_ONLY, "Friends Only"},
      {UNKNOWN, "Unknown Flag 0x1000 (Arbitration Only Stats)"}};

  const std::map<SessionFlags, std::string> extended = {
      {SINGLEPLAYER_WITH_STATS, "Singleplayer with Stats"},
      {LIVE_MULTIPLAYER_STANDARD, "LIVE: Multiplayer"},
      {LIVE_MULTIPLAYER_RANKED, "LIVE: Multiplayer Ranked"},
      {GROUP_LOBBY, "Group Lobby"},
      {GROUP_GAME, "Group Game"}};

  for (const auto& entry : basic) {
    if (HasSessionFlag(flags, entry.first)) {
      session_description.append(entry.second + ", ");
    }
  }

  XELOGI("Session Description: {}", session_description);
  session_description.clear();

  for (const auto& entry : extended) {
    if (HasSessionFlag(flags, entry.first)) {
      session_description.append(entry.second + ", ");
    }
  }

  XELOGI("Session Extended Description: {}", session_description);
}

}  // namespace kernel
}  // namespace xe
