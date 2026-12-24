/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <limits>
#include <ranges>
#include <span>

#include "xenia/kernel/xam/apps/xlivebase_app.h"

#include <regex>

#include <xenia/kernel/util/xex2_info.h>
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/guest_string_writer.h"
#include "xenia/kernel/xam/unmarshaller/generic_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/schema_in_memory.h"
#include "xenia/kernel/xam/unmarshaller/xaccount_getuserinfo_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xinvite_send_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xlivebase_task.h"
#include "xenia/kernel/xam/unmarshaller/xonline_query_search_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xstorage_delete_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xstorage_download_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xstorage_enumerate_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xstorage_upload_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xstring_verify_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xuser_estimate_rank_for_ratings_unmarshaller.h"
#include "xenia/kernel/xam/unmarshaller/xuser_findusers_unmarshaller.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_modules.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/ui/imgui_host_notification.h"

DEFINE_bool(stub_xlivebase, false,
            "Return success for all unimplemented XLiveBase calls.", "Live");

DECLARE_bool(xstorage_backend);

DECLARE_bool(xstorage_user_data_backend);

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

// Deleted XOnline Functions
// XGenresEnumerate (Blades) - 0x00050090
// XEnumerateTitlesByFilter (Blades) - 0x00050091
//
// These functions no longer exist in the latest online schema, their ordinals
// are not found. Blades likely wouldn't run on the latest version of XAM which
// includes the latest online schema. Therefore this usually wouldn't be an
// issue.
//
// We would need to support multiple versions of XLiveBase/online schema to fix
// this issue. Currently these message IDs do not conflict with any known usage
// therefore we can retain the functionality for now.
// Alternatively we could rely on the ordinal for async tasks instead of message
// ID?

namespace {

// Returns the requested page of items, empty when start_index is out of range.
template <std::ranges::viewable_range R>
auto Paginate(R&& items, uint32_t start_index, uint32_t max_count) {
  return std::views::all(std::forward<R>(items)) |
         std::views::drop(start_index) | std::views::take(max_count);
}

}  // namespace

using util::GuestStringWriter;

XLiveBaseApp::XLiveBaseApp(KernelState* kernel_state)
    : App(kernel_state, 0xFC) {}

// Convert message ID to latest online schema.
uint32_t XLiveBaseApp::GetDispatchMessageID(uint32_t message,
                                            uint32_t buffer_ptr,
                                            uint32_t buffer_length) const {
  if (buffer_length != sizeof(XLIVEBASE_ASYNC_MESSAGE)) {
    return message;
  }

  SchemaInMemory schema(kernel_state_);
  schema.Bind(kernel_state_->xam_state()->GetOnlineSchemaAddress());

  const GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);
  XLivebaseAsyncTask task = unmarshaller.GetAsyncTask();
  SchemaInMemory title_schema = task.GetTitleSchema();

  const std::string function_name =
      schema.GetOrdinalFunctionName(task.GetXLiveAsyncTask()->ordinal);

  XELOGD("{}({:08X}, {:08X})",
         function_name.empty() ? "Unknown" : function_name, buffer_ptr,
         buffer_length);

  // If title (Dashboard/Avatar Editor) loads schema via XamGetOnlineSchema then
  // version will match.
  if (title_schema.SchemaVersion() == schema.SchemaVersion()) {
    return message;
  }

  uint16_t new_schema_index = 0;
  bool found = schema.XLookupSchemaIndexFromOrdinal(
      task.GetXLiveAsyncTask()->ordinal, &new_schema_index);

  const uint32_t message_id =
      found ? new_schema_index | kAsyncSchemaIndexMask : message;

  if (!found) {
    XELOGI("XLiveBase ordinal not found: {:04X}",
           task.GetXLiveAsyncTask()->ordinal.get());
    assert_always();
  }

  return message_id;
}

/// <param name="buffer_ptr"> - Generic param1 could be anything.</param>
/// <param name="buffer_length"> - Generic param2 could be anything.</param>
X_HRESULT XLiveBaseApp::ExecuteDispatchMessage(uint32_t message,
                                               uint32_t buffer_ptr,
                                               uint32_t buffer_length,
                                               uint32_t* extended_error) {
  // NOTE: buffer_length may be zero or valid.
  uint8_t* buffer = memory_->TranslateVirtual<uint8_t*>(buffer_ptr);

  const uint32_t message_id =
      GetDispatchMessageID(message, buffer_ptr, buffer_length);

  switch (message_id) {
    case 0x00050002: {
      return XInviteSend(buffer_ptr);
    }
    case 0x00050008: {
      return XStorageDelete(buffer_ptr);
    }
    case 0x00050009: {
      // 534507D4, 555307D7, 545107D1
      return XStorageDownloadToMemory(buffer_ptr, extended_error);
    }
    case 0x0005000A: {
      // 4D5307D3, 415607F7, 584108F0, 5454082B, 545407F8, 575207FD, 555307D7
      return XStorageEnumerate(buffer_ptr);
    }
    case 0x0005000B: {
      // 43430821, 4E4D07D3
      return XStorageUploadFromMemory(buffer_ptr);
    }
    case 0x0005000C: {
      // 57520829, 4156081C, 415607D2
      return XStringVerify(buffer_ptr);
    }
    case 0x0005000D: {
      // 4D5307EA, 58410889
      return XUserEstimateRankForRating(buffer_ptr);
    }
    case 0x0005000E: {
      // 584113E8
      return XUserFindUsers(buffer_ptr);
    }
    case 0x0005000F: {
      // 454107DB, 4D530AA5, 454107F1
      return XAccountGetUserInfo(buffer_ptr);
    }
    case 0x00050010: {
      // 45418979
      return XAccountGetUserInfo(buffer_ptr);
    }
    case 0x0005006E: {
      // 4D5307D3, 4D5307D1, 545407E2, 545407E3, 545407D2, 545407D3, 534507D4
      return XOnlineQuerySearch(buffer_ptr);
    }
    case 0x00050090: {
      // Deleted XOnline Function
      XELOGD("XGenresEnumerate({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XGenresEnumerate(buffer_ptr);
    }
    case 0x00050091: {
      // Deleted XOnline Function
      XELOGD("XEnumerateTitlesByFilter({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XEnumerateTitlesByFilter(buffer_ptr);
    }
    case 0x000500B0: {
      return XAccountGetUserInfo(buffer_ptr);
    }
    case 0x000500C6: {
      return XAccountGetPointsBalance(buffer_ptr);
    }
    case 0x000500F7: {
      return XOfferingContentEnumerate(buffer_ptr);
    }
    case 0x000500FE: {
      return XGetBannerList(buffer_ptr);
    }
    case 0x000500FF: {
      return XGetBannerListHot(buffer_ptr);
    }
    case 0x00050104: {
      return XOfferingSubscriptionEnumerate(buffer_ptr);
    }
    case 0x00050119: {
      return XPassportGetMemberName(buffer_ptr);
    }
    case 0x0005012B: {
      return XUserValidateAvatarManifest(buffer_ptr);
    }
    case 0x00058003: {
      assert_true(!buffer_ptr || !buffer_length);
      // Called on startup of dashboard
      XELOGD("XLiveBaseLogonGetHR({:08X}, {:08X})", buffer_ptr, buffer_length);
      const uint32_t live_connection_state =
          kernel_state_->xam_state()->user_tracker()->GetLogonState();

      return live_connection_state;
    }
    case 0x00058004: {
      assert_true(!buffer_length || buffer_length == sizeof(uint32_t));
      XELOGD("XOnlineGetLogonID({:08X})", buffer_ptr);
      xe::store_and_swap<uint32_t>(
          buffer, kernel_state_->xam_state()->user_tracker()->GetLogonID());
      return X_E_SUCCESS;
    }
    case 0x00058006: {
      assert_true(!buffer_length || buffer_length == sizeof(uint32_t));
      XELOGD("XOnlineGetNatType({:08X})", buffer_ptr);

      if (!kernel_state_->xam_state()->user_tracker()->LoggedInToLive()) {
        return X_ONLINE_E_LOGON_NOT_LOGGED_ON;
      }

      xe::store_and_swap<uint32_t>(buffer, X_NAT_TYPE::NAT_OPEN);
      return X_E_SUCCESS;
    }
    case 0x00058007: {
      XELOGD("XOnlineGetServiceInfo({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XOnlineGetServiceInfo(buffer_ptr, buffer_length);
    }
    case 0x00058009: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(X_CONTENT_GET_MARKETPLACE_COUNTS));
      XELOGD("XContentGetMarketplaceCounts({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XContentGetMarketplaceCounts(buffer_ptr);
    }
    case 0x0005800A: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XLIVEBASE_UPDATE_ACCESS_TIMES));
      XELOGD("XUpdateAccessTimes({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XUpdateAccessTimes(buffer_ptr);
    }
    case 0x0005800C: {
      assert_true(!buffer_length);
      // 464F0800
      XELOGD("XUserMuteListAdd({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XUserMuteListAdd(buffer_ptr);
    }
    case 0x0005800D: {
      assert_true(!buffer_length);
      // 464F0800
      XELOGD("XUserMuteListRemove({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XUserMuteListRemove(buffer_ptr);
    }
    case 0x0005800E: {
      // 513107D9
      XELOGD("XUserMuteListQuery({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XUserMuteListQuery(buffer_ptr, buffer_length);
    }
    case 0x00058017: {
      assert_true(!buffer_length);
      XELOGD("GetNextSequenceMessage({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return GetNextSequenceMessage(buffer_ptr);
    }
    case 0x00058019: {
      // 54510846
      XELOGD("XPresenceCreateEnumerator({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XPresenceCreateEnumerator(buffer_ptr, buffer_length);
    }
    case 0x0005801C: {
      XELOGD("XPresenceGetState({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XPresenceGetState(buffer_ptr, buffer_length);
    }
    case 0x0005801E: {
      // 54510846
      XELOGD("XPresenceSubscribe({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XPresenceSubscribe(buffer_ptr, buffer_length);
    }
    case 0x0005801F: {
      // 545107D1
      XELOGD("XPresenceUnsubscribe({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XPresenceUnsubscribe(buffer_ptr, buffer_length);
    }
    case 0x00058020: {
      XELOGD("XFriendsCreateEnumerator({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XFriendsCreateEnumerator(buffer_ptr, buffer_length);
    }
    case 0x00058023: {
      // 584107D7
      // 5841091C expects xuid_invitee
      XELOGD("XInviteGetAcceptedInfo({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XInviteGetAcceptedInfo(buffer_ptr, buffer_length);
    }
    case 0x00058024: {
      XELOGD("XMessageEnumerate({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XMessageEnumerate(buffer_ptr, buffer_length);
    }
    case 0x00058032: {
      assert_true(!buffer_length);
      XELOGD("XOnlineGetTaskProgress({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XOnlineGetTaskProgress(buffer_ptr);
    }
    case 0x00058035: {
      assert_true(!buffer_length);
      XELOGD("XStorageBuildServerPath({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      // 4D5307EA, 4E4D07D3 (Builds Clip Path)
      return XStorageBuildServerPath(buffer_ptr);
    }
    case 0x00058037: {
      // Used in older games such as Crackdown, FM2, Saints Row 1
      XELOGD("XPresenceInitializeLegacy({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XPresenceInitialize(buffer_ptr, buffer_length);
    }
    case 0x00058044: {
      XELOGD("XPresenceUnsubscribe({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XPresenceUnsubscribe(buffer_ptr, buffer_length);
    }
    case 0x00058046: {
      // Used in newer games such as Forza 4, MW3, FH2
      //
      // Required to be successful for 4D530910 to detect signed-in profile
      XELOGD("XPresenceInitialize({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XPresenceInitialize(buffer_ptr, buffer_length);
    }
    case 0x00058056: {
      XELOGD("XPresenceInitializeEx({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XPresenceInitialize(buffer_ptr, buffer_length);
    }
    case 0x0005806A: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XLIVEBASE_WEBSERVICETASK_CALL));
      XELOGD("XOnlineCallWebService({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XOnlineCallWebService(buffer_ptr);
    }
    case 0x00058072: {
      XELOGD("XOnlineGetWebServiceTaskBufferSize({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XOnlineGetWebServiceTaskBufferSize(buffer_ptr);
    }
  }

  auto xlivebase_log = fmt::format(
      "{} XLIVEBASE message app={:08X}, msg={:08X}, buffer_ptr={:08X}, "
      "buffer_length={:08X}",
      cvars::stub_xlivebase ? "Stubbed" : "Unimplemented", app_id(), message_id,
      buffer_ptr, buffer_length);

  XELOGE("{}", xlivebase_log);

  return cvars::stub_xlivebase ? X_E_SUCCESS : X_E_FAIL;
}

X_HRESULT XLiveBaseApp::XPresenceInitialize(uint32_t buffer_ptr,
                                            uint32_t buffer_length) {
  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 1);

  const X_PRESENCE_INITIALIZE* initialize =
      memory_->TranslateVirtual<X_PRESENCE_INITIALIZE*>(buffer_length);

  const uint32_t max_peer_subscriptions = xe::load_and_swap<uint32_t>(
      memory_->TranslateVirtual(static_cast<uint32_t>(
          initialize->max_peer_subscriptions.argument_value_ptr)));

  if (max_peer_subscriptions > X_ONLINE_PEER_SUBSCRIPTIONS) {
    return X_ONLINE_E_NOTIFICATION_TOO_MANY_SUBS;
  }

  if (!max_peer_subscriptions) {
    return X_E_INVALIDARG;
  }

  const auto presence_manager = kernel_state_->presence_manager();

  if (presence_manager->IsInitialized()) {
    return X_E_FAIL;
  }

  presence_manager->Initialize(max_peer_subscriptions);

  return X_E_SUCCESS;
}

// Presence information for peers will be registered if they're not friends and
// will be returned in XPresenceCreateEnumerator.
X_HRESULT XLiveBaseApp::XPresenceSubscribe(uint32_t buffer_ptr,
                                           uint32_t buffer_length) {
  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 3);

  const X_PRESENCE_SUBSCRIBE* subscribe_args =
      memory_->TranslateVirtual<X_PRESENCE_SUBSCRIBE*>(buffer_length);

  const uint32_t user_index = xe::load_and_swap<uint32_t>(
      memory_->TranslateVirtual(static_cast<uint32_t>(
          subscribe_args->user_index.argument_value_ptr)));
  const uint32_t num_peers =
      xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(
          static_cast<uint32_t>(subscribe_args->peers.argument_value_ptr)));

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfile(user_index);

  if (!user_profile || !user_profile->IsSignedInToLive()) {
    return X_E_NO_SUCH_USER;
  }

  const uint32_t xuid_address =
      static_cast<uint32_t>(subscribe_args->peer_xuids_ptr.argument_value_ptr);

  if (!xuid_address) {
    return X_E_INVALIDARG;
  }

  const xe::be<uint64_t>* peer_xuids =
      memory_->TranslateVirtual<xe::be<uint64_t>*>(xuid_address);

  const auto user_xuid = user_profile->xuid();
  const auto presence_manager = kernel_state_->presence_manager();

  if (std::find(peer_xuids, peer_xuids + num_peers,
                user_profile->GetOnlineXUID()) != peer_xuids + num_peers) {
    return X_ONLINE_E_NOTIFICATION_SELF_SUB;
  }

  if (!presence_manager->IsInitialized()) {
    return X_ONLINE_E_NOTIFICATION_NOT_INITIALIZED;
  }

  // All users share the limit.
  const uint64_t subscriptions =
      static_cast<uint64_t>(presence_manager->GetSubscribedPeersTotal()) +
      num_peers;

  if (subscriptions > presence_manager->GetMaxPeerSubscriptions()) {
    return X_ONLINE_E_NOTIFICATION_TOO_MANY_SUBS;
  }

  for (uint32_t i = 0; i < num_peers; i++) {
    const xe::be<uint64_t> peer_xuid = peer_xuids[i];

    if (!presence_manager->Subscribe(user_xuid, peer_xuid)) {
      XELOGI("{}: Failed to subscribe peer: {:016X}", __func__,
             peer_xuid.get());
    }
  }

  return X_E_SUCCESS;
}

// Presence information for peers will not longer be returned in
// XPresenceCreateEnumerator unless they're friends.
X_HRESULT XLiveBaseApp::XPresenceUnsubscribe(uint32_t buffer_ptr,
                                             uint32_t buffer_length) {
  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 3);

  const X_PRESENCE_UNSUBSCRIBE* unsubscribe_args =
      memory_->TranslateVirtual<X_PRESENCE_UNSUBSCRIBE*>(buffer_length);

  const uint32_t user_index = xe::load_and_swap<uint32_t>(
      memory_->TranslateVirtual(static_cast<uint32_t>(
          unsubscribe_args->user_index.argument_value_ptr)));
  const uint32_t num_peers =
      xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(
          static_cast<uint32_t>(unsubscribe_args->peers.argument_value_ptr)));

  if (!kernel_state_->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_INVALIDARG;
  }

  if (num_peers <= 0) {
    return X_E_INVALIDARG;
  }

  const uint32_t xuid_address = static_cast<uint32_t>(
      unsubscribe_args->peer_xuids_ptr.argument_value_ptr);

  if (!xuid_address) {
    return X_E_INVALIDARG;
  }

  const xe::be<uint64_t>* peer_xuids =
      memory_->TranslateVirtual<xe::be<uint64_t>*>(xuid_address);

  const auto user_xuid =
      kernel_state_->xam_state()->GetUserProfile(user_index)->xuid();

  for (uint32_t i = 0; i < num_peers; i++) {
    const xe::be<uint64_t> peer_xuid = peer_xuids[i];

    if (!kernel_state_->presence_manager()->Unsubscribe(user_xuid, peer_xuid)) {
      XELOGI("{}: Failed to unsubscribe peer: {:016X}", __func__,
             peer_xuid.get());
    }
  }

  return X_E_SUCCESS;
}

// Return presence information for a user's friends and subscribed peers.
X_HRESULT XLiveBaseApp::XPresenceCreateEnumerator(uint32_t buffer_ptr,
                                                  uint32_t buffer_length) {
  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  assert_true(kernel_state_->presence_manager()->IsInitialized());

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 7);

  const X_PRESENCE_CREATE* create_args = reinterpret_cast<X_PRESENCE_CREATE*>(
      memory_->TranslateVirtual(buffer_length));

  const uint32_t user_index =
      xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(
          static_cast<uint32_t>(create_args->user_index.argument_value_ptr)));
  const uint32_t num_peers =
      xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(
          static_cast<uint32_t>(create_args->num_peers.argument_value_ptr)));
  const uint32_t max_peers =
      xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(
          static_cast<uint32_t>(create_args->max_peers.argument_value_ptr)));
  const uint32_t starting_index = xe::load_and_swap<uint32_t>(
      memory_->TranslateVirtual(static_cast<uint32_t>(
          create_args->starting_index.argument_value_ptr)));
  const uint32_t xuid_address =
      static_cast<uint32_t>(create_args->peer_xuids_ptr.argument_value_ptr);
  const uint32_t buffer_address =
      static_cast<uint32_t>(create_args->buffer_length_ptr.argument_value_ptr);
  const uint32_t handle_address = static_cast<uint32_t>(
      create_args->enumerator_handle_ptr.argument_value_ptr);

  const xe::be<uint64_t>* peer_xuids_ptr =
      memory_->TranslateVirtual<xe::be<uint64_t>*>(xuid_address);
  uint32_t* buffer_size_ptr =
      memory_->TranslateVirtual<uint32_t*>(buffer_address);
  uint32_t* handle_ptr = memory_->TranslateVirtual<uint32_t*>(handle_address);

  if (!handle_address) {
    return X_E_INVALIDARG;
  }

  *handle_ptr = 0;

  if (!buffer_address) {
    return X_E_INVALIDARG;
  }

  *buffer_size_ptr = 0;

  if (num_peers <= 0) {
    return X_E_INVALIDARG;
  }

  if (max_peers > X_ONLINE_MAX_FRIENDS) {
    return X_E_INVALIDARG;
  }

  if (starting_index > num_peers) {
    return X_E_INVALIDARG;
  }

  if (!xuid_address) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state_->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto user_xuid =
      kernel_state_->xam_state()->GetUserProfile(user_index)->xuid();

  auto e = make_object<XStaticEnumerator<X_ONLINE_PRESENCE>>(kernel_state_,
                                                             max_peers);
  auto result = e->Initialize(user_index, app_id(), 0x5801A, 0x5801B, 0);

  if (XFAILED(result)) {
    return result;
  }

  const auto peer_xuids =
      std::vector<uint64_t>(peer_xuids_ptr, peer_xuids_ptr + num_peers);

  for (uint32_t i = starting_index; i < num_peers; i++) {
    const xe::be<uint64_t> peer_xuid = peer_xuids[i];

    const auto friends_manager = kernel_state_->friends_manager();
    const auto presence_manager = kernel_state_->presence_manager();

    auto item = e->AppendItem();

    if (friends_manager->IsFriend(user_xuid, peer_xuid)) {
      const auto presence =
          friends_manager->GetFriendPresence(user_xuid, peer_xuid);

      if (presence.has_value()) {
        *item = presence.value();
      }
    } else if (presence_manager->IsSubscribed(user_xuid, peer_xuid)) {
      const auto subscription =
          presence_manager->GetSubscription(user_xuid, peer_xuid);

      if (subscription.has_value()) {
        *item = subscription.value();
      }
    }

    // Peers without presence are returned with only their XUID.
    item->xuid = peer_xuid;
  }

  const uint32_t presence_buffer_size =
      static_cast<uint32_t>(e->items_per_enumerate() * e->item_size());

  *buffer_size_ptr = xe::byte_swap<uint32_t>(presence_buffer_size);

  *handle_ptr = xe::byte_swap<uint32_t>(e->handle());

  return X_E_SUCCESS;
}

// Backwards compatible XLSP
X_HRESULT XLiveBaseApp::XOnlineQuerySearch(uint32_t buffer_ptr) {
  // Usually called after success returned from XOnlineGetServiceInfo.

  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XQuerySearchUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  unmarshaller.PrettyPrintAttributesSpec();

  unmarshaller.ZeroResults();

  QUERY_SEARCH_RESULT* results_ptr =
      unmarshaller.Results<QUERY_SEARCH_RESULT>();

  const auto services = kernel_state_->GetXboxLiveAPI()->GetServices();

  results_ptr->total_results =
      static_cast<uint32_t>(services->QuerySearchResults().size());
  results_ptr->returned_results =
      static_cast<uint32_t>(services->QuerySearchResults().size());
  results_ptr->num_result_attributes = static_cast<uint32_t>(
      unmarshaller.SpecAttributes().size() * results_ptr->returned_results);

  X_ONLINE_QUERY_ATTRIBUTE* attributes_ptr =
      reinterpret_cast<X_ONLINE_QUERY_ATTRIBUTE*>(results_ptr + 1);

  uint32_t attributes_address =
      memory_->HostToGuestVirtual(std::to_address(attributes_ptr));

  results_ptr->attributes_ptr = attributes_address;

  // Store attribute payloads immediately after the attribute array in the
  // title-allocated results buffer.
  uint8_t* binary_alloc_ptr = reinterpret_cast<uint8_t*>(
      attributes_ptr + results_ptr->num_result_attributes);

  for (uint32_t gateway_index = 0;
       const auto& gateway : services->QuerySearchResults()) {
    uint32_t attribute_index = static_cast<uint32_t>(
        gateway_index * unmarshaller.SpecAttributes().size());

    for (auto const& attribute : unmarshaller.SpecAttributes()) {
      uint32_t attribute_type = attribute.type;

      // Non LSP attributes are handled by their datatype.
      switch (attribute_type) {
        case X_ONLINE_LSP_ATTRIBUTE_TSADDR:
        case X_ONLINE_LSP_ATTRIBUTE_XNKID:
        case X_ONLINE_LSP_ATTRIBUTE_KEY:
        case X_ONLINE_LSP_ATTRIBUTE_USER:
        case X_ONLINE_LSP_ATTRIBUTE_PARAM_USER:
          break;
        default:
          attribute_type &= X_ATTRIBUTE_DATATYPE_MASK;
          break;
      }

      switch (attribute_type) {
        case X_ONLINE_LSP_ATTRIBUTE_TSADDR: {
          assert_false(attribute.length != sizeof(TSADDR));

          uint32_t TSADDR_address =
              memory_->HostToGuestVirtual(binary_alloc_ptr);
          std::memcpy(binary_alloc_ptr, &gateway.address, sizeof(TSADDR));
          binary_alloc_ptr += sizeof(TSADDR);

          attributes_ptr[attribute_index].attribute_id =
              X_ONLINE_LSP_ATTRIBUTE_TSADDR;
          attributes_ptr[attribute_index].info.blob.length = sizeof(TSADDR);
          attributes_ptr[attribute_index].info.blob.value_ptr = TSADDR_address;
        } break;
        case X_ONLINE_LSP_ATTRIBUTE_XNKID: {
          assert_false(attribute.length != sizeof(XNKID));

          uint32_t XNKID_address =
              memory_->HostToGuestVirtual(binary_alloc_ptr);
          xe::be<uint64_t> session_id = GenerateSessionId(XNKID_ONLINE_SERVER);
          std::memcpy(binary_alloc_ptr, &session_id, sizeof(XNKID));
          binary_alloc_ptr += sizeof(XNKID);

          attributes_ptr[attribute_index].attribute_id =
              X_ONLINE_LSP_ATTRIBUTE_XNKID;
          attributes_ptr[attribute_index].info.blob.length = sizeof(XNKID);
          attributes_ptr[attribute_index].info.blob.value_ptr = XNKID_address;
        } break;
        case X_ONLINE_LSP_ATTRIBUTE_KEY: {
          assert_false(attribute.length != sizeof(XNKEY));

          uint32_t XNKEY_address =
              memory_->HostToGuestVirtual(binary_alloc_ptr);
          GenerateIdentityExchangeKey(
              reinterpret_cast<XNKEY*>(binary_alloc_ptr));
          binary_alloc_ptr += sizeof(XNKEY);

          attributes_ptr[attribute_index].attribute_id =
              X_ONLINE_LSP_ATTRIBUTE_KEY;
          attributes_ptr[attribute_index].info.blob.length = sizeof(XNKEY);
          attributes_ptr[attribute_index].info.blob.value_ptr = XNKEY_address;
        } break;
        case X_ONLINE_LSP_ATTRIBUTE_USER:
          attributes_ptr[attribute_index].attribute_id =
              X_ONLINE_LSP_ATTRIBUTE_USER;
          break;
        case X_ONLINE_LSP_ATTRIBUTE_PARAM_USER:
          attributes_ptr[attribute_index].attribute_id =
              X_ONLINE_LSP_ATTRIBUTE_PARAM_USER;
          break;
        case X_ATTRIBUTE_DATATYPE_INTEGER:
          attributes_ptr[attribute_index].attribute_id = attribute.type;
          attributes_ptr[attribute_index].info.integer.length = 0;
          attributes_ptr[attribute_index].info.integer.value = 0;
          break;
        case X_ATTRIBUTE_DATATYPE_STRING: {
          // 4D5307D1 & 4D5307D3 use X_ATTRIBUTE_DATATYPE_STRING as a gateway
          // filter.
          const std::u16string& value = gateway.filter;

          const size_t max_chars = std::min<size_t>(
              attribute.length / sizeof(char16_t),
              X_MAX_STRING_ATTRIBUTE_LENGTH / sizeof(char16_t));

          // Including terminator.
          const size_t length = std::min(value.size() + 1, max_chars);

          uint32_t string_address = 0;

          if (length) {
            string_address = memory_->HostToGuestVirtual(binary_alloc_ptr);
            char16_t* string_ptr =
                reinterpret_cast<char16_t*>(binary_alloc_ptr);
            xe::string_util::copy_and_swap_truncating(string_ptr, value,
                                                      length);
            binary_alloc_ptr += length * sizeof(char16_t);
          }

          attributes_ptr[attribute_index].attribute_id = attribute.type;
          attributes_ptr[attribute_index].info.string.length =
              static_cast<uint32_t>(length);
          attributes_ptr[attribute_index].info.string.value_ptr =
              string_address;
        } break;
        case X_ATTRIBUTE_DATATYPE_BLOB:
          attributes_ptr[attribute_index].attribute_id = attribute.type;
          attributes_ptr[attribute_index].info.blob.length = 0;
          attributes_ptr[attribute_index].info.blob.value_ptr = 0;
          break;
        default:
          assert_always();
          break;
      }

      attribute_index++;
    }

    gateway_index++;
  }

  XELOGI("{}: Total Gateways: {}, Returned Gateways: {}, Attributes: {}",
         __func__, results_ptr->total_results.get(),
         results_ptr->returned_results.get(), unmarshaller.NumAttributes());

  return X_E_SUCCESS;
}

// Check whether XLSP services are available
X_HRESULT XLiveBaseApp::XOnlineGetServiceInfo(uint32_t service_id,
                                              uint32_t service_info) {
  if (!kernel_state_->xam_state()->user_tracker()->LoggedInToLive()) {
    return X_ONLINE_E_LOGON_NOT_LOGGED_ON;
  }

  const auto services = kernel_state_->GetXboxLiveAPI()->GetServices();
  const auto& results = services->ServicesResults();

  const auto service = std::find_if(
      results.cbegin(), results.cend(),
      [service_id](const auto& result) { return result.id == service_id; });

  if (service == results.cend()) {
    return X_ONLINE_E_LOGON_SERVICE_NOT_REQUESTED;
  }

  if (service_info) {
    X_ONLINE_SERVICE_INFO* service_info_ptr =
        memory_->TranslateVirtual<X_ONLINE_SERVICE_INFO*>(service_info);

    *service_info_ptr = *service;
  }

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XFriendsCreateEnumerator(uint32_t buffer_ptr,
                                                 uint32_t buffer_length) {
  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  // 5841128F and 58410A57 don't call XPresenceInitialize before
  // XFriendsCreateEnumerator, maybe it's not mandatory?

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 5);

  X_CREATE_FRIENDS_ENUMERATOR* friends_enumerator =
      memory_->TranslateVirtual<X_CREATE_FRIENDS_ENUMERATOR*>(buffer_length);

  const uint32_t user_index = xe::load_and_swap<uint32_t>(
      memory_->TranslateVirtual(static_cast<uint32_t>(
          friends_enumerator->user_index.argument_value_ptr)));
  const uint32_t friends_starting_index = xe::load_and_swap<uint32_t>(
      memory_->TranslateVirtual(static_cast<uint32_t>(
          friends_enumerator->friends_starting_index.argument_value_ptr)));
  const uint32_t friends_amount = xe::load_and_swap<uint32_t>(
      memory_->TranslateVirtual(static_cast<uint32_t>(
          friends_enumerator->friends_amount.argument_value_ptr)));
  const uint32_t buffer_address =
      static_cast<uint32_t>(friends_enumerator->buffer_ptr.argument_value_ptr);
  const uint32_t handle_address =
      static_cast<uint32_t>(friends_enumerator->handle_ptr.argument_value_ptr);

  uint32_t* buffer_size_ptr =
      memory_->TranslateVirtual<uint32_t*>(buffer_address);
  uint32_t* handle_ptr = memory_->TranslateVirtual<uint32_t*>(handle_address);

  if (!handle_address) {
    return X_E_INVALIDARG;
  }

  // 41560834 and 45410923 expect invalid handle of 0 (not -1) for failure,
  // therefore set as soon as possible.
  *handle_ptr = 0;

  if (!buffer_address) {
    return X_E_INVALIDARG;
  }

  *buffer_size_ptr = 0;

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (friends_starting_index >= X_ONLINE_MAX_FRIENDS) {
    return X_E_INVALIDARG;
  }

  if (!friends_amount || friends_amount > X_ONLINE_MAX_FRIENDS) {
    return X_E_INVALIDARG;
  }

  auto const profile = kernel_state_->xam_state()->GetUserProfile(user_index);

  if (!profile || !profile->IsSignedInToLive()) {
    return X_E_INVALIDARG;
  }

  auto e = object_ref<FriendsEnumerator>(
      new FriendsEnumerator(kernel_state_, friends_amount));

  auto result = e->Initialize(-1, app_id(), 0x58021, 0x58022, 0);

  if (XFAILED(result)) {
    return result;
  }

  for (uint32_t i = friends_starting_index; i < X_ONLINE_MAX_FRIENDS; i++) {
    const auto peer = kernel_state_->friends_manager()->GetFriendFromIndex(
        profile->xuid(), i);

    if (peer.has_value()) {
      e->AppendItem(peer.value());
    }
  }

  const uint32_t friends_buffer_size =
      static_cast<uint32_t>(e->items_per_enumerate() * e->item_size());

  *buffer_size_ptr = xe::byte_swap<uint32_t>(friends_buffer_size);

  *handle_ptr = xe::byte_swap<uint32_t>(e->handle());
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XInviteSend(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  // Current session must have PRESENCE flag.

  XInviteSendUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  new xe::ui::HostNotificationWindow(
      kernel_state_->emulator()->imgui_drawer(), "Invites aren't supported!",
      xe::to_utf8(unmarshaller.DisplayString()), 0);

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XInviteGetAcceptedInfo(uint32_t buffer_ptr,
                                               uint32_t buffer_length) {
  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 2);

  const X_INVITE_GET_ACCEPTED_INFO* accepted_info =
      memory_->TranslateVirtual<X_INVITE_GET_ACCEPTED_INFO*>(buffer_length);

  const uint32_t user_index =
      xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(
          static_cast<uint32_t>(accepted_info->user_index.argument_value_ptr)));

  X_INVITE_INFO* invite_info = memory_->TranslateVirtual<X_INVITE_INFO*>(
      static_cast<uint32_t>(accepted_info->invite_info.argument_value_ptr));

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfile(user_index);

  if (!user_profile || !user_profile->IsSignedInToLive()) {
    return X_E_INVALIDARG;
  }

  *invite_info = user_profile->GetSelfInvite();

  // Reset self invite
  user_profile->SetSelfInvite({});

  if (!invite_info->xuid_inviter) {
    return X_ONLINE_E_SESSION_NOT_FOUND;
  }

  const auto presence = kernel_state_->presence_manager()->GetFriendsPresence(
      user_profile->xuid(), {invite_info->xuid_inviter});

  uint64_t session_id = 0;

  if (!presence->PlayersPresence().empty()) {
    session_id = presence->PlayersPresence().front().SessionID();
  }

  if (!session_id) {
    return X_ONLINE_E_SESSION_NOT_FOUND;
  }

  const auto session = kernel_state_->GetXboxLiveAPI()->XSessionGet(session_id);

  if (!session.SessionID_UInt()) {
    return X_ONLINE_E_SESSION_NOT_FOUND;
  }

  std::set<uint64_t> local_members = {};

  for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
    const auto profile = kernel_state_->xam_state()->GetUserProfile(i);

    if (profile && profile->IsLiveEnabled()) {
      local_members.insert(profile->GetOnlineXUID());
    }
  }

  kernel_state_->GetXboxLiveAPI()->SessionPreJoin(session_id, local_members);

  Uint64toXNKID(session.SessionID_UInt(), &invite_info->host_info.sessionID);
  GenerateIdentityExchangeKey(&invite_info->host_info.keyExchangeKey);

  XLiveAPI::GetXnAddrFromSessionObject(session,
                                       &invite_info->host_info.hostAddress);

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::GenericMarshalled(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  const std::string task_url = unmarshaller.GetAsyncTask().GetTaskUrl();

  XELOGI("{}:: URL: {}", __func__, task_url);

  uint8_t* args_ptr = unmarshaller.DeserializeReinterpret<uint8_t>();

  if (!args_ptr) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  uint8_t* results_ptr = unmarshaller.Results<uint8_t>();

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XUserMuteListQuery(uint32_t buffer_ptr,
                                           uint32_t buffer_length) {
  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  X_MUTE_LIST_QUERY* remote_player_ptr =
      memory_->TranslateVirtual<X_MUTE_LIST_QUERY*>(buffer_ptr);

  if (remote_player_ptr->user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!IsOnlineXUID(remote_player_ptr->remote_xuid)) {
    return X_E_INVALIDARG;
  }

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfile(remote_player_ptr->user_index);

  // Is mute list used with systemlink?

  if (!user_profile || !user_profile->IsSignedInToLive()) {
    remote_player_ptr->result = X_ERROR_NOT_LOGGED_ON;
    return X_ONLINE_E_LOGON_NOT_LOGGED_ON;
  }

  xe::be<uint32_t>* mute_list_ptr =
      memory_->TranslateVirtual<xe::be<uint32_t>*>(buffer_length);

  *mute_list_ptr =
      kernel_state_->xam_state()->friends_manager()->QueryMuteListUser(
          user_profile->xuid(), remote_player_ptr->remote_xuid.get());

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XUserMuteListAdd(uint32_t buffer_ptr) {
  X_MUTE_LIST_QUERY* remote_player_ptr =
      memory_->TranslateVirtual<X_MUTE_LIST_QUERY*>(buffer_ptr);

  if (remote_player_ptr->user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!IsOnlineXUID(remote_player_ptr->remote_xuid)) {
    return X_E_INVALIDARG;
  }

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfile(remote_player_ptr->user_index);

  if (!user_profile) {
    return X_ONLINE_E_LOGON_NOT_LOGGED_ON;
  }

  bool muted = kernel_state_->xam_state()->friends_manager()->AddMuteListUser(
      user_profile->xuid(), remote_player_ptr->remote_xuid.get());

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XUserMuteListRemove(uint32_t buffer_ptr) {
  X_MUTE_LIST_QUERY* remote_player_ptr =
      memory_->TranslateVirtual<X_MUTE_LIST_QUERY*>(buffer_ptr);

  if (remote_player_ptr->user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!IsOnlineXUID(remote_player_ptr->remote_xuid)) {
    return X_E_INVALIDARG;
  }

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfile(remote_player_ptr->user_index);

  if (!user_profile) {
    return X_ONLINE_E_LOGON_NOT_LOGGED_ON;
  }

  bool unmuted =
      kernel_state_->xam_state()->friends_manager()->RemoveMuteListUser(
          user_profile->xuid(), remote_player_ptr->remote_xuid.get());

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XAccountGetUserInfo(uint32_t buffer_ptr) {
  // 41560855 (TU 7+)

  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  if (!xboxkrnl::XexCheckExecutablePrivilege(XEX_PRIVILEGE_PII_ACCESS)) {
    XELOGW("{}: Title doesn't have PII access privilege", __func__);
    return X_ONLINE_E_ACCESS_DENIED;
  }

  XAccountGetUserInfoUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  X_GET_USER_INFO_RESPONSE* user_info_response_ptr =
      unmarshaller.Results<X_GET_USER_INFO_RESPONSE>();

  unmarshaller.ZeroResults();

  // Strings are packed after the response in the same order as
  // XAccountGetUserInfoResponseSize.
  char16_t* string_ptr =
      reinterpret_cast<char16_t*>(user_info_response_ptr + 1);

  auto write_string = [&](std::u16string_view value, uint32_t max_size,
                          xe::be<uint16_t>& length,
                          xe::be<uint32_t>& guest_ptr) {
    length = static_cast<uint16_t>(
        string_util::copy_and_swap_truncating(string_ptr, value, max_size));
    guest_ptr = memory_->HostToGuestVirtual(std::to_address(string_ptr));
    string_ptr += max_size;
  };

  X_ADDRESS_INFO& address_info = user_info_response_ptr->address_info;

  write_string(u"First Name", MAX_FIRSTNAME_SIZE,
               user_info_response_ptr->first_name_length,
               user_info_response_ptr->first_name);
  write_string(u"Last Name", MAX_LASTNAME_SIZE,
               user_info_response_ptr->last_name_length,
               user_info_response_ptr->last_name);
  // 4D530AA5 wants an email, dereferences it without a null check
  write_string(u"example@email.com", MAX_EMAIL_SIZE,
               user_info_response_ptr->email_length,
               user_info_response_ptr->email);
  write_string(u"1 Street", MAX_STREET_SIZE, address_info.street_1_length,
               address_info.street_1);
  write_string(u"", MAX_STREET_SIZE, address_info.street_2_length,
               address_info.street_2);
  write_string(u"City", MAX_CITY_SIZE, address_info.city_length,
               address_info.city);
  write_string(u"District", MAX_DISTRICT_SIZE, address_info.district_length,
               address_info.district);
  write_string(u"State", MAX_STATE_SIZE, address_info.state_length,
               address_info.state);
  write_string(u"00000", MAX_POSTALCODE_SIZE, address_info.postal_code_length,
               address_info.postal_code);

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfileAny(unmarshaller.XUID());

  if (user_profile) {
    user_info_response_ptr->language_id =
        static_cast<uint16_t>(user_profile->GetLanguage());
    user_info_response_ptr->country_id =
        static_cast<uint8_t>(user_profile->GetCountry());
  }

  user_info_response_ptr->msft_optin = 0;
  user_info_response_ptr->parter_optin = 0;
  // Matches XamUserGetAgeGroup returning X_USER_AGE_GROUP::ADULT
  user_info_response_ptr->age = 18;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XStorageEnumerate(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XStorageEnumerateUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  // Fixed 415607F7 from crashing.
  unmarshaller.ZeroResults();

  X_STORAGE_ENUMERATE_RESULTS* results_ptr =
      unmarshaller.Results<X_STORAGE_ENUMERATE_RESULTS>();

  auto user_profle =
      kernel_state_->xam_state()->GetUserProfile(unmarshaller.UserIndex());

  const std::string guest_enumeration_path =
      xe::to_utf8(unmarshaller.ServerPath());
  const std::string host_enumeration_path_base =
      ConvertGuestServerPathToHostServerPath(guest_enumeration_path);

  const uint32_t results_size =
      unmarshaller.GetAsyncTask().GetXLiveAsyncTask()->results_size;

  if (results_size < sizeof(X_STORAGE_ENUMERATE_RESULTS)) {
    return X_E_INVALIDARG;
  }

  const size_t bytes_per_item = sizeof(X_STORAGE_FILE_INFO) +
                                X_ONLINE_MAX_PATHNAME_LENGTH * sizeof(char16_t);

  const uint32_t available_to_return_items = static_cast<uint32_t>(
      (results_size - sizeof(X_STORAGE_ENUMERATE_RESULTS)) / bytes_per_item);

  X_STORAGE_FILE_INFO* items_array_ptr =
      reinterpret_cast<X_STORAGE_FILE_INFO*>(results_ptr + 1);

  uint32_t items_address =
      memory_->HostToGuestVirtual(std::to_address(items_array_ptr));

  results_ptr->items_ptr = items_address;

  char16_t* items_path_name_array_ptr =
      reinterpret_cast<char16_t*>(items_array_ptr + available_to_return_items);

  X_STATUS result = X_E_SUCCESS;

  if (!available_to_return_items) {
    return X_E_INVALIDARG;
  }

  X_STORAGE_FACILITY facility_type =
      GetStorageFacilityTypeFromGuestServerPath(guest_enumeration_path);

  if (facility_type != X_STORAGE_FACILITY::FACILITY_PER_TITLE) {
    XELOGI("{}: Unsupported Storage Facility: {}", __func__,
           static_cast<uint32_t>(facility_type));
    return X_E_FAIL;
  }

  bool route_backend =
      cvars::xstorage_backend &&
      (cvars::xstorage_user_data_backend ||
       facility_type != X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE);

  const uint32_t starting_index = unmarshaller.StartingIndex();
  const uint32_t max_items = std::min<uint32_t>(
      unmarshaller.MaxResultsToReturn(), available_to_return_items);

  bool enumerated_backend = false;

  if (route_backend) {
    const auto enumeration_result =
        kernel_state_->GetXboxLiveAPI()->XStorageEnumerate(
            host_enumeration_path_base, starting_index + max_items);

    const auto& enumerated_files = enumeration_result.first;
    enumerated_backend = enumeration_result.second;

    for (uint32_t item_index = 0;
         const auto& entry :
         Paginate(enumerated_files->Items(), starting_index, max_items)) {
      std::string filename = utf8::find_name_from_path(entry.FilePath(), '/');

      // Path must use /
      std::u16string guest_backend_item_path = xe::to_utf16(
          ConvertHostServerPathToGuestServerPath(entry.FilePath()));

      char16_t* item_path_ptr =
          std::to_address(items_path_name_array_ptr +
                          (item_index * (X_ONLINE_MAX_PATHNAME_LENGTH)));

      uint32_t item_path_address = memory_->HostToGuestVirtual(item_path_ptr);

      xe::string_util::copy_and_swap_truncating(
          item_path_ptr, guest_backend_item_path, X_ONLINE_MAX_PATHNAME_LENGTH);

      items_array_ptr[item_index].path_name = static_cast<uint16_t>(
          xe::string_util::size_in_bytes(guest_backend_item_path));
      items_array_ptr[item_index].path_name_ptr = item_path_address;

      items_array_ptr[item_index].title_id = entry.TitleID();
      items_array_ptr[item_index].title_version = entry.TitleVersion();
      items_array_ptr[item_index].owner_puid = entry.OwnerPUID();
      items_array_ptr[item_index].country_id = entry.CountryID();
      items_array_ptr[item_index].content_type = entry.ContentType();
      items_array_ptr[item_index].storage_size =
          entry.StorageSize();  // XStorageDownloadToMemory -> buffer_size
                                // 464F07ED
      items_array_ptr[item_index].installed_size =
          entry.InstalledSize();  // XStorageDownloadToMemory -> buffer_size
                                  // 45410914
      items_array_ptr[item_index].ft_created =
          static_cast<uint64_t>(entry.Created());
      items_array_ptr[item_index].ft_last_modified =
          static_cast<uint64_t>(entry.LastModified());

      results_ptr->num_items_returned += 1;

      XELOGI("{}: Added storage item: {}", __func__, filename);

      item_index++;
    }

    if (enumerated_backend) {
      // 544307D1 reads the first item whenever the total is non-zero.
      const uint32_t num_items_returned = results_ptr->num_items_returned;
      const uint32_t total_num_items =
          std::max(enumerated_files->TotalNumItems(),
                   static_cast<uint32_t>(enumerated_files->Items().size()));

      results_ptr->total_num_items = num_items_returned ? total_num_items : 0;
      result = X_E_SUCCESS;
    }
  }

  if (!route_backend || !enumerated_backend) {
    const std::string symlink_enumeration_path =
        ConvertGuestServerPathToHostSymlinkPath(guest_enumeration_path);

    std::string filename =
        utf8::find_name_from_path(guest_enumeration_path, '/');

    std::string item_parent =
        std::filesystem::path(symlink_enumeration_path).parent_path().string();

    vfs::Entry* folder = kernel_state_->file_system()->ResolvePath(item_parent);

    // Wildcard (*) matches zero or more characters.
    xe::filesystem::WildcardEngine enumeration_engine;
    enumeration_engine.SetRule(filename);

    size_t itr_index = 0;
    std::vector<vfs::Entry*> entries = {};

    vfs::Entry* entry = nullptr;

    if (folder) {
      do {
        entry = folder->IterateChildren(enumeration_engine, &itr_index);

        if (entry) {
          if (!(entry->attributes() & X_FILE_ATTRIBUTE_DIRECTORY)) {
            entries.push_back(entry);
          }
        }
      } while (entry);
    }

    // Total is every matching file, only the requested items are returned.
    const uint32_t total_num_items = static_cast<uint32_t>(entries.size());

    // Files are returned in order from most to least recently modified.
    std::sort(entries.begin(), entries.end(),
              [](const vfs::Entry* entry_1, const vfs::Entry* entry_2) {
                return entry_1->write_timestamp() > entry_2->write_timestamp();
              });

    for (uint32_t item_index = 0;
         const auto entry : Paginate(entries, starting_index, max_items)) {
      // Path must use /
      std::u16string guest_item_path;

      if (auto pos = guest_enumeration_path.rfind('/');
          pos != std::string::npos) {
        std::string guest_item_path_parent =
            guest_enumeration_path.substr(0, pos);

        guest_item_path = xe::to_utf16(
            fmt::format("{}/{}", guest_item_path_parent, entry->name()));
      }

      char16_t* item_path_ptr =
          std::to_address(items_path_name_array_ptr +
                          (item_index * (X_ONLINE_MAX_PATHNAME_LENGTH)));

      uint32_t item_path_address = memory_->HostToGuestVirtual(item_path_ptr);

      xe::string_util::copy_and_swap_truncating(
          item_path_ptr, guest_item_path.c_str(), X_ONLINE_MAX_PATHNAME_LENGTH);

      items_array_ptr[item_index].path_name = static_cast<uint16_t>(
          xe::string_util::size_in_bytes(guest_item_path));
      items_array_ptr[item_index].path_name_ptr = item_path_address;

      const uint32_t size_bytes = static_cast<uint32_t>(entry->size());

      uint8_t country_id = kernel_state_->xconfig()->ReadSetting<uint8_t>(
          XCONFIG_USER_CATEGORY, XCONFIG_USER_COUNTRY);

      items_array_ptr[item_index].title_id = kernel_state_->title_id();
      items_array_ptr[item_index].title_version = 0;
      items_array_ptr[item_index].owner_puid = 0;
      items_array_ptr[item_index].country_id = country_id;
      items_array_ptr[item_index].content_type = X_STORAGE_CONTENT_TYPE_BLOB;
      items_array_ptr[item_index].storage_size =
          size_bytes;  // XStorageDownloadToMemory -> buffer_size 464F07ED
      items_array_ptr[item_index].installed_size =
          size_bytes;  // XStorageDownloadToMemory -> buffer_size 45410914
      items_array_ptr[item_index].ft_created = entry->create_timestamp();
      items_array_ptr[item_index].ft_last_modified = entry->write_timestamp();

      results_ptr->num_items_returned += 1;

      XELOGI("{}: Added storage item: {}", __func__, entry->name());

      item_index++;
    }

    results_ptr->total_num_items = total_num_items;
    result = X_E_SUCCESS;
  }

  XELOGI(
      "{}: Available Items Space: {}, Storage Items: {}, Start Index: {}, Max "
      "Items: {}, Server Path: {}",
      __func__, available_to_return_items,
      results_ptr->num_items_returned.get(), starting_index,
      unmarshaller.MaxResultsToReturn(), guest_enumeration_path);

  return result;
}

X_HRESULT XLiveBaseApp::XStringVerify(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XStringVerifyUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  unmarshaller.ZeroResults();

  STRING_VERIFY_RESPONSE* responses_ptr =
      unmarshaller.Results<STRING_VERIFY_RESPONSE>();

  for (auto const& string_to_verify : unmarshaller.StringToVerify()) {
    XELOGI("{}: {}", __func__, string_to_verify);
  }

  uint32_t response_result_address =
      memory_->HostToGuestVirtual(std::to_address(responses_ptr + 1));

  X_HRESULT* response_results_ptr =
      memory_->TranslateVirtual<X_HRESULT*>(response_result_address);

  for (uint32_t i = 0; i < unmarshaller.NumStrings(); i++) {
    response_results_ptr[i] = X_E_SUCCESS;
  }

  responses_ptr->num_strings = unmarshaller.NumStrings();
  responses_ptr->string_result_ptr = response_result_address;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XUserEstimateRankForRating(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XUserEstimateRankForRatingUnmarshaller unmarshaller(kernel_state_,
                                                      buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  unmarshaller.ZeroResults();

  const uint32_t max_num_ranks_results =
      (unmarshaller.GetAsyncTask().GetXLiveAsyncTask()->results_size -
       sizeof(X_USER_ESTIMATE_RANK_RESULTS)) /
      sizeof(uint32_t);

  X_USER_ESTIMATE_RANK_RESULTS* estimate_rank_results_ptr =
      unmarshaller.Results<X_USER_ESTIMATE_RANK_RESULTS>();

  xe::be<uint32_t>* ranks =
      reinterpret_cast<xe::be<uint32_t>*>(estimate_rank_results_ptr + 1);

  // 58410889 expects ptr even if num_ranks is 0.
  estimate_rank_results_ptr->ranks_ptr =
      memory_->HostToGuestVirtual(std::to_address(ranks));

  const std::vector<X_USER_RANK_REQUEST>& rank_requests =
      unmarshaller.StatsEstimateRanks();

  for (const auto& rank_request : rank_requests) {
    XELOGI("{}: View ID: {:08X} i64Rating: {:016X}", __func__,
           rank_request.view_id.get(), rank_request.i64Rating.get());
  }

  if (!kernel_state_->xam_state()->user_tracker()->LoggedInToLive()) {
    return X_E_SUCCESS;
  }

  // Games use the estimated rank to determine if attachments such as clips
  // should be uploaded.
  const std::vector<uint32_t> estimated_ranks =
      kernel_state_->GetXboxLiveAPI()->EstimateRanks(kernel_state_->title_id(),
                                                     rank_requests);

  const uint32_t num_ranks = std::min<uint32_t>(
      std::min<uint32_t>(static_cast<uint32_t>(estimated_ranks.size()),
                         static_cast<uint32_t>(rank_requests.size())),
      max_num_ranks_results);

  for (uint32_t i = 0; i < num_ranks; i++) {
    ranks[i] = estimated_ranks[i];
  }

  estimate_rank_results_ptr->num_ranks = num_ranks;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XStorageDelete(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XStorageDeleteUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  const std::string guest_item_path = xe::to_utf8(unmarshaller.ServerPath());
  const std::string host_item_path_base =
      ConvertGuestServerPathToHostServerPath(guest_item_path);

  X_STATUS result = X_E_FAIL;

  X_STORAGE_FACILITY facility_type =
      GetStorageFacilityTypeFromGuestServerPath(guest_item_path);

  if (facility_type != X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE) {
    XELOGI("{}: Unsupported Storage Facility: {}", __func__,
           static_cast<uint32_t>(facility_type));
    return X_ONLINE_E_STORAGE_INVALID_FACILITY;
  }

  bool route_backend =
      cvars::xstorage_backend &&
      (cvars::xstorage_user_data_backend ||
       facility_type != X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE);

  if (route_backend) {
    const std::string host_item_path =
        kernel_state_->GetXboxLiveAPI()->BuildEndpoint(
            fmt::format("xstorage/{}", host_item_path_base));

    bool deleted =
        kernel_state_->GetXboxLiveAPI()->XStorageDelete(host_item_path);

    result = deleted ? X_E_SUCCESS : X_E_FAIL;
  }

  if (!route_backend || result) {
    const std::string symlink_item_path =
        ConvertGuestServerPathToHostSymlinkPath(guest_item_path);

    vfs::Entry* storage_item =
        kernel_state_->file_system()->ResolvePath(symlink_item_path);

    if (storage_item) {
      result = storage_item->Delete() ? X_E_SUCCESS : X_E_FAIL;
    } else {
      result = X_ONLINE_E_STORAGE_FILE_NOT_FOUND;
    }
  }

  XELOGI("{}: {}", __func__, guest_item_path);

  return result;
}

// XStorageDownloadToMemory:
// 41560817, 545107D1 (TU0), 4D5307D6
//
// Expects X_ONLINE_E_STORAGE_FILE_NOT_FOUND as extended error and
// X_ERROR_FUNCTION_FAILED as result.
X_HRESULT XLiveBaseApp::XStorageDownloadToMemory(uint32_t buffer_ptr,
                                                 uint32_t* extended_error) {
  // 41560817, 513107D5, 513107D9, 415607DD, 415607DD

  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XStorageDownloadToMemoryUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  unmarshaller.ZeroResults();

  X_STORAGE_DOWNLOAD_TO_MEMORY_RESULTS* download_results_ptr =
      unmarshaller.Results<X_STORAGE_DOWNLOAD_TO_MEMORY_RESULTS>();

  std::span<uint8_t> download_buffer = unmarshaller.GetDownloadBuffer();

  const std::string guest_item_to_download =
      xe::to_utf8(unmarshaller.ServerPath());
  const std::string host_item_to_download_base =
      ConvertGuestServerPathToHostServerPath(guest_item_to_download);

  X_STATUS result = X_E_SUCCESS;

  X_STORAGE_FACILITY facility_type =
      GetStorageFacilityTypeFromGuestServerPath(guest_item_to_download);

  // 4C4107D6 expects correct XUID otherwise fails to load downloaded content.
  // Since we don't return this information in the response we can try and
  // extract it locally as a workaround.
  uint64_t xuid_owner = 0;

  const std::optional<std::smatch> parsed_path =
      ParseGuestServerPath(guest_item_to_download);

  switch (facility_type) {
    case FACILITY_GAME_CLIP: {
      if (parsed_path.has_value()) {
        xuid_owner = xe::string_util::from_string<uint64_t>(
            parsed_path.value()[1].str(), true);
      }
    } break;
    case FACILITY_PER_TITLE: {
      // What XUID would be used here?
    } break;
    case FACILITY_PER_USER_TITLE: {
      if (parsed_path.has_value()) {
        xuid_owner = xe::string_util::from_string<uint64_t>(
            parsed_path.value()[2].str(), true);
      }
    } break;
    default: {
      // What XUID would be used for other content?
    } break;
  }

  bool route_backend =
      cvars::xstorage_backend &&
      (cvars::xstorage_user_data_backend ||
       facility_type != X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE);

  if (route_backend) {
    const std::string host_item_to_download_path =
        kernel_state_->GetXboxLiveAPI()->BuildEndpoint(
            fmt::format("xstorage/{}", host_item_to_download_base));

    const std::vector<uint8_t> buffer =
        kernel_state_->GetXboxLiveAPI()->XStorageDownload(
            host_item_to_download_path);

    if (!buffer.empty()) {
      if (buffer.size() > download_buffer.size_bytes()) {
        XELOGI("{}: Provided file size {}b is larger than expected {}b",
               __func__, buffer.size(), download_buffer.size_bytes());
        result = X_ERROR_FUNCTION_FAILED;

        if (extended_error) {
          *extended_error = X_E_INSUFFICIENT_BUFFER;
        }

        return result;
      }

      std::memcpy(download_buffer.data(), buffer.data(), buffer.size());

      // Possible solution: Use custom HTTP header or encode binary in base64
      // with metadata
      download_results_ptr->xuid_owner = xuid_owner;
      download_results_ptr->bytes_total = static_cast<uint32_t>(buffer.size());
      download_results_ptr->ft_created = time(nullptr);

      result = X_E_SUCCESS;
    } else {
      result = X_ERROR_FUNCTION_FAILED;

      if (extended_error) {
        *extended_error = X_ONLINE_E_STORAGE_FILE_NOT_FOUND;
      }
    }
  }

  if (!route_backend || result) {
    const std::string symlink_item_to_download_path =
        ConvertGuestServerPathToHostSymlinkPath(guest_item_to_download);

    std::string filename =
        utf8::find_name_from_path(guest_item_to_download, '/');

    xe::vfs::File* output_file;
    xe::vfs::FileAction action = {};

    X_STATUS open_result = kernel_state_->file_system()->OpenFile(
        nullptr, symlink_item_to_download_path, xe::vfs::FileDisposition::kOpen,
        xe::vfs::FileAccess::kFileReadData, false, true, &output_file, &action);

    if (!open_result) {
      std::vector<uint8_t> file_data =
          std::vector<uint8_t>(output_file->entry()->size());

      size_t bytes_read = 0;
      open_result = output_file->ReadSync(
          {file_data.data(), output_file->entry()->size()}, 0, &bytes_read);

      if (!open_result) {
        if (bytes_read > unmarshaller.BufferSize()) {
          XELOGI("{}: Provided file size {}b is larger than expected {}b",
                 __func__, bytes_read, unmarshaller.BufferSize());
          result = X_ERROR_FUNCTION_FAILED;

          if (extended_error) {
            *extended_error = X_E_INSUFFICIENT_BUFFER;
          }

          return result;
        }

        std::memcpy(download_buffer.data(), file_data.data(), bytes_read);

        download_results_ptr->xuid_owner = xuid_owner;
        download_results_ptr->bytes_total = static_cast<uint32_t>(bytes_read);
        download_results_ptr->ft_created =
            output_file->entry()->create_timestamp();

        result = X_E_SUCCESS;
      } else {
        XELOGI("{}: Failed to download: {}", __func__, filename);
        result = X_ERROR_FUNCTION_FAILED;

        if (extended_error) {
          *extended_error = X_ONLINE_E_STORAGE_FILE_NOT_FOUND;
        }
      }

      output_file->Destroy();
    } else {
      XELOGI("{}: {} doesn't exist!", __func__, filename);
      result = X_ERROR_FUNCTION_FAILED;

      if (extended_error) {
        *extended_error = X_ONLINE_E_STORAGE_FILE_NOT_FOUND;
      }
    }
  }

  XELOGI("{}: Downloaded Bytes: {}b, Buffer Size: {}b, Server Path: {}",
         __func__, download_results_ptr->bytes_total.get(),
         unmarshaller.BufferSize(), guest_item_to_download);

  return result;
}

X_HRESULT XLiveBaseApp::XStorageUploadFromMemory(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XStorageUploadToMemoryUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfile(unmarshaller.UserIndex());

  // TODO:
  // We should include content owner XUID during upload so it's available for
  // download.
  const uint64_t xuid_owner = user_profile ? user_profile->GetOnlineXUID() : 0;

  std::span<uint8_t> upload_buffer = unmarshaller.GetUploadBuffer();

  const std::string guest_upload_file_path =
      xe::to_utf8(unmarshaller.ServerPath());
  const std::string host_upload_file_path_base =
      ConvertGuestServerPathToHostServerPath(guest_upload_file_path);

  std::string filename =
      utf8::find_name_from_path(host_upload_file_path_base, '/');

  X_STATUS result = X_E_FAIL;

  X_STORAGE_FACILITY facility_type =
      GetStorageFacilityTypeFromGuestServerPath(guest_upload_file_path);

  bool route_backend =
      cvars::xstorage_backend &&
      (cvars::xstorage_user_data_backend ||
       facility_type != X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE);

  if (route_backend) {
    const std::string host_upload_file_path =
        kernel_state_->GetXboxLiveAPI()->BuildEndpoint(
            fmt::format("xstorage/{}", host_upload_file_path_base));

    X_STORAGE_UPLOAD_RESULT uploaded_result =
        kernel_state_->GetXboxLiveAPI()->XStorageUpload(host_upload_file_path,
                                                        upload_buffer);

    switch (uploaded_result) {
      case X_STORAGE_UPLOAD_RESULT::UPLOADED:
        result = X_E_SUCCESS;
        break;
      case X_STORAGE_UPLOAD_RESULT::NOT_MODIFIED:
        result = X_ONLINE_S_STORAGE_FILE_NOT_MODIFIED;
        break;
      case X_STORAGE_UPLOAD_RESULT::PAYLOAD_TOO_LARGE:
        result = X_ONLINE_E_STORAGE_FILE_IS_TOO_BIG;
        break;
      case X_STORAGE_UPLOAD_RESULT::UPLOAD_ERROR:
      default:
        result = X_E_FAIL;
        break;
    }
  }

  if (!route_backend || result == X_E_FAIL) {
    const std::string symlink_upload_file_path =
        ConvertGuestServerPathToHostSymlinkPath(guest_upload_file_path);

    std::string upload_file_path_parent =
        std::filesystem::path(symlink_upload_file_path).parent_path().string();

    // Check if entry exists
    vfs::Entry* entry =
        kernel_state_->file_system()->ResolvePath(upload_file_path_parent);

    if (entry) {
      vfs::File* upload_file = nullptr;
      vfs::FileAction action;

      result = kernel_state_->file_system()->OpenFile(
          nullptr, symlink_upload_file_path, vfs::FileDisposition::kOverwriteIf,
          vfs::FileAccess::kGenericWrite, false, true, &upload_file, &action);

      if (!result) {
        size_t bytes_written = 0;
        result = upload_file->WriteSync(
            {upload_buffer.data(), unmarshaller.BufferSize()}, 0,
            &bytes_written);

        // Update the size of the entry for XStorageDownloadToMemory
        upload_file->entry()->update();

        upload_file->Destroy();
      }
    }
  }

  switch (result) {
    case X_E_SUCCESS:
      XELOGI("{}: Uploaded {}", __func__, filename);
      break;
    case X_ONLINE_S_STORAGE_FILE_NOT_MODIFIED:
      XELOGI("{}: Uploaded {} (Not Modified)", __func__, filename);
      break;
    case X_E_FAIL:
      XELOGI("{}: Uploading {} failed with error {:08X}", __func__, filename,
             result);
      break;
  }

  XELOGI("{}: Size: {}b, Path: {}", __func__, unmarshaller.BufferSize(),
         guest_upload_file_path);

  return result;
}

X_HRESULT XLiveBaseApp::XStorageBuildServerPath(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  X_STORAGE_BUILD_SERVER_PATH* args =
      memory_->TranslateVirtual<X_STORAGE_BUILD_SERVER_PATH*>(buffer_ptr);

  if (args->user_index >= XUserMaxUserCount &&
      args->user_index != XUserIndexNone) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state_->xam_state()->user_tracker()->LoggedInToLive()) {
    return X_ONLINE_E_LOGON_NOT_LOGGED_ON;
  }

  uint64_t xuid = 0;

  if (args->user_index == XUserIndexNone) {
    xuid = args->xuid;

    if (!xuid) {
      return X_E_INVALIDARG;
    }
  } else {
    const auto user_profile =
        kernel_state_->xam_state()->GetUserProfile(args->user_index);

    if (!user_profile) {
      return X_ONLINE_E_LOGON_NOT_LOGGED_ON;
    }

    xuid = user_profile->GetOnlineXUID();
  }

  if (!args->server_path_length_ptr) {
    return X_E_INVALIDARG;
  }

  auto read_filename = [args, this]() -> std::string {
    if (!args->file_name_ptr) {
      return "";
    }

    char16_t* filename_ptr =
        memory_->TranslateVirtual<char16_t*>(args->file_name_ptr);

    std::u16string filename =
        xe::string_util::read_u16string_and_swap(filename_ptr);
    std::string filename_str = xe::to_utf8(filename);

    return filename_str;
  };

  // Return path in guest format and use our own host path format for backend
  // and symlink.
  std::u16string guest_path;
  std::string host_path_base;

  std::string storage_type;

  X_STORAGE_FACILITY_INFO_GAME_CLIP* game_clip_info_ptr = nullptr;

  switch (args->storage_location) {
    case X_STORAGE_FACILITY::FACILITY_GAME_CLIP: {
      if (!args->storage_location_info_ptr ||
          args->storage_location_info_size !=
              sizeof(X_STORAGE_FACILITY_INFO_GAME_CLIP)) {
        return X_E_INVALIDARG;
      }

      game_clip_info_ptr =
          kernel_state_->memory()
              ->TranslateVirtual<X_STORAGE_FACILITY_INFO_GAME_CLIP*>(
                  args->storage_location_info_ptr);

      // Filename can be provided but we don't use it for clips because it can
      // be empty.
      const std::string filename = read_filename();

      XELOGI("{}: Leaderboard ID: {:08X}", __func__,
             game_clip_info_ptr->leaderboard_id.get());

      uint32_t view_id = game_clip_info_ptr->leaderboard_id;

      const auto stats_view =
          kernel_state_->emulator()->game_info_database()->GetStatsView(
              view_id);

      guest_path =
          to_utf16(fmt::format("//xestats/u:{:016x}/{:08x}/{:08x}", xuid,
                               kernel_state_->title_id(), view_id));

      host_path_base = fmt::format("clips/title/{:08X}/{:016X}/{:08X}",
                                   kernel_state_->title_id(), xuid, view_id);

      storage_type = "Game Clip";
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_TITLE: {
      if (args->storage_location_info_ptr || args->storage_location_info_size) {
        return X_E_INVALIDARG;
      }

      const std::string filename = read_filename();

      if (filename.empty()) {
        return X_E_INVALIDARG;
      }

      guest_path = to_utf16(fmt::format("//title.{:08x}/t:{:08x}/{}",
                                        kernel_state_->title_id(),
                                        kernel_state_->title_id(), filename));

      host_path_base =
          fmt::format("title/{:08X}/{}", kernel_state_->title_id(), filename);

      storage_type = "Per Title";
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE: {
      if (args->storage_location_info_ptr || args->storage_location_info_size) {
        return X_E_INVALIDARG;
      }

      const std::string filename = read_filename();

      if (filename.empty()) {
        return X_E_INVALIDARG;
      }

      guest_path = to_utf16(fmt::format("//tuser.{:08x}/u:{:016x}/{:08x}/{}",
                                        kernel_state_->title_id(), xuid,
                                        kernel_state_->title_id(), filename));

      host_path_base = fmt::format("user/{:016X}/title/{:08X}/{}", xuid,
                                   kernel_state_->title_id(), filename);

      storage_type = "Per User Title";
    } break;
    default:
      return X_ONLINE_E_STORAGE_INVALID_FACILITY;
  }

  uint32_t server_path_length = 0;

  if (args->server_path_ptr) {
    // 53510823 passes the queried length in characters, not bytes.
    const size_t required_length =
        xe::string_util::size_in_bytes(guest_path, true) / sizeof(char16_t);

    // Ensure server path buffer has enough space
    if (args->server_path_length_ptr) {
      server_path_length = xe::load_and_swap<uint32_t>(
          memory_->TranslateVirtual(args->server_path_length_ptr));

      if (server_path_length < required_length) {
        return X_E_INVALIDARG;
      }
    }

    char16_t* server_path_ptr =
        memory_->TranslateVirtual<char16_t*>(args->server_path_ptr);

    xe::string_util::copy_and_swap_truncating(
        server_path_ptr, guest_path.data(), server_path_length);
  }

  if (args->server_path_length_ptr) {
    server_path_length = guest_path.size() + 1;

    xe::store_and_swap<uint32_t>(
        memory_->TranslateVirtual(args->server_path_length_ptr),
        server_path_length);
  }

  X_STATUS result = X_E_SUCCESS;

  bool route_backend =
      cvars::xstorage_backend &&
      (cvars::xstorage_user_data_backend ||
       args->storage_location != X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE);

  if (route_backend) {
    const std::string host_server_path =
        kernel_state_->GetXboxLiveAPI()->BuildEndpoint(
            fmt::format("xstorage/{}", host_path_base));

    const std::string valid_backend_path =
        std::filesystem::path(host_server_path).parent_path().string();

    X_STORAGE_BUILD_SERVER_PATH_RESULT build_result =
        kernel_state_->GetXboxLiveAPI()->XStorageBuildServerPath(
            valid_backend_path);

    if (build_result == X_STORAGE_BUILD_SERVER_PATH_RESULT::Created ||
        build_result == X_STORAGE_BUILD_SERVER_PATH_RESULT::Found) {
      result = X_E_SUCCESS;
    } else {
      result = X_ERROR_FUNCTION_FAILED;
    }
  }

  if (!route_backend || result) {
    const std::string symlink_path =
        fmt::format("{}{}", xstorage_symboliclink,
                    utf8::fix_path_separators(host_path_base));

    const std::string valid_symlink_path =
        std::filesystem::path(symlink_path).parent_path().string();

    // Check if entry exists
    vfs::Entry* entry =
        kernel_state_->file_system()->ResolvePath(valid_symlink_path);

    if (!entry) {
      // Prepare path for splitting
      std::string starting_dir = valid_symlink_path;
      std::replace(starting_dir.begin(), starting_dir.end(), ':',
                   kGuestPathSeparator);

      const auto path_parts = xe::utf8::split_path(starting_dir);

      if (path_parts.size() > 2) {
        starting_dir = path_parts[1];
      }

      // XSTORAGE entry
      vfs::Entry* xstorage_entry =
          kernel_state_->file_system()->ResolvePath(xstorage_symboliclink);

      if (xstorage_entry) {
        // Create root entry
        vfs::Entry* dir_entry = xstorage_entry->CreateEntry(
            starting_dir, xe::vfs::FileAttributeFlags::kFileAttributeDirectory);

        // Create child entries
        vfs::Entry* entries = kernel_state_->file_system()->CreatePath(
            valid_symlink_path,
            xe::vfs::FileAttributeFlags::kFileAttributeDirectory);

        // Update entry
        entry = kernel_state_->file_system()->ResolvePath(valid_symlink_path);

        if (entry) {
          result = X_E_SUCCESS;
          XELOGI("{}: Created Path: {}", __func__, valid_symlink_path);
        } else {
          result = X_E_FAIL;
          XELOGW("{}: Failed to create path: {}", __func__, valid_symlink_path);
        }
      }
    } else {
      result = X_E_SUCCESS;
      XELOGI("{}: Found Path: {}", __func__, valid_symlink_path);
    }
  }

  std::string desc = "Unknown Facility";

  switch (args->storage_location) {
    case X_STORAGE_FACILITY::FACILITY_GAME_CLIP:
      if (game_clip_info_ptr) {
        desc = fmt::format("Clip ID: {:08X}",
                           game_clip_info_ptr->leaderboard_id.get());
      }
      break;
    case X_STORAGE_FACILITY::FACILITY_PER_TITLE:
    case X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE:
      desc = fmt::format("Filename: {}", read_filename());
      break;
  }

  XELOGI("{}: {}, Storage Type: {}", __func__, desc, storage_type);

  return result;
}

X_HRESULT XLiveBaseApp::XOnlineGetTaskProgress(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  const X_GET_TASK_PROGRESS* task_progress =
      memory_->TranslateVirtual<X_GET_TASK_PROGRESS*>(buffer_ptr);

  if (!task_progress->overlapped_ptr) {
    return X_E_INVALIDARG;
  }

  void* overlapped = memory_->TranslateVirtual(task_progress->overlapped_ptr);

  // Task has completed
  if (XOverlappedGetResult(overlapped) != X_ERROR_IO_PENDING) {
    return X_E_INVALIDARG;
  }

  // Tasks don't track progress yet.
  const uint32_t percent_complete = 0;
  const uint64_t numerator = 0;
  const uint64_t denominator = 0;

  if (task_progress->percent_complete_ptr) {
    xe::store_and_swap<uint32_t>(
        memory_->TranslateVirtual(task_progress->percent_complete_ptr),
        percent_complete);
  }

  if (task_progress->numerator_ptr) {
    xe::store_and_swap<uint64_t>(
        memory_->TranslateVirtual(task_progress->numerator_ptr), numerator);
  }

  if (task_progress->denominator_ptr) {
    xe::store_and_swap<uint64_t>(
        memory_->TranslateVirtual(task_progress->denominator_ptr), denominator);
  }

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::GetNextSequenceMessage(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XLIVEBASE_GET_SEQUENCE* data_ptr =
      memory_->TranslateVirtual<XLIVEBASE_GET_SEQUENCE*>(buffer_ptr);

  data_ptr->seq_num = 0;

  // Size in bytes of args to deserialize
  data_ptr->msg_length = sizeof(BASE_MSG_HEADER);

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XUserFindUsers(uint32_t buffer_ptr) {
  // 584113E8, 58410B5D

  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XUserFindUsersUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  // Fixed 58410B5D
  unmarshaller.ZeroResults();

  FIND_USERS_RESPONSE* results_ptr =
      unmarshaller.Results<FIND_USERS_RESPONSE>();

  std::vector<FIND_USER_INFO> find_users = {};
  std::vector<FIND_USER_INFO> resolved_users = {};

  for (auto const& user : unmarshaller.Users()) {
    const uint64_t xuid = xe::byte_swap(user.xuid);

    const auto user_profile =
        kernel_state_->xam_state()->GetUserProfileLive(xuid);

    // Only lookup non-local users
    if (user_profile) {
      FIND_USER_INFO local_user = user;

      local_user.xuid = xuid;
      xe::string_util::copy_truncating(local_user.gamertag,
                                       user_profile->name().c_str(),
                                       sizeof(local_user.gamertag));

      resolved_users.push_back(local_user);
    } else if (xuid != 0) {
      find_users.push_back(user);
    }
  }

  if (!find_users.empty()) {
    auto resolved = kernel_state_->GetXboxLiveAPI()
                        ->GetFindUsers(find_users)
                        ->GetResolvedUsers();

    resolved_users.insert(resolved_users.end(), resolved.begin(),
                          resolved.end());
  }

  uint32_t users_address =
      memory_->HostToGuestVirtual(std::to_address(results_ptr + 1));

  FIND_USER_INFO* user_results_ptr =
      memory_->TranslateVirtual<FIND_USER_INFO*>(users_address);

  std::copy(resolved_users.cbegin(), resolved_users.cend(), user_results_ptr);

  results_ptr->results_size = static_cast<uint32_t>(resolved_users.size());
  results_ptr->users_address = users_address;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XContentGetMarketplaceCounts(uint32_t buffer_ptr) {
  // 5454082B

  X_CONTENT_GET_MARKETPLACE_COUNTS* marketplace_counts_ptr =
      kernel_state_->memory()
          ->TranslateVirtual<X_CONTENT_GET_MARKETPLACE_COUNTS*>(buffer_ptr);

  X_OFFERING_CONTENTAVAILABLE_RESULT* results_ptr =
      kernel_state_->memory()
          ->TranslateVirtual<X_OFFERING_CONTENTAVAILABLE_RESULT*>(
              marketplace_counts_ptr->results_ptr);

  memset(results_ptr, 0, sizeof(X_OFFERING_CONTENTAVAILABLE_RESULT));

  const auto user_profile = kernel_state_->xam_state()->GetUserProfile(
      marketplace_counts_ptr->user_index);

  XELOGD("{}: Content Categories: {:08X}", __func__,
         marketplace_counts_ptr->content_categories.get());

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XAccountGetPointsBalance(uint32_t buffer_ptr) {
  // Blades Dashboard v1888

  // Current Balance in sub menus:
  // All New Demos and Trailers
  // More Videos and Downloads
  // Address: 92433368

  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  XACCOUNT_GET_POINTS_BALANCE_REQUEST* points_balance_request_ptr =
      unmarshaller
          .DeserializeReinterpret<XACCOUNT_GET_POINTS_BALANCE_REQUEST>();

  if (!points_balance_request_ptr) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  X_GET_POINTS_BALANCE_RESPONSE* points_balance_results_ptr =
      unmarshaller.Results<X_GET_POINTS_BALANCE_RESPONSE>();

  points_balance_results_ptr->balance = 1000000000;
  points_balance_results_ptr->dmp_account_status =
      DMP_STATUS_TYPE::DMP_STATUS_ACTIVE;
  points_balance_results_ptr->response_flags =
      GET_POINTS_BALANCE_RESPONSE_FLAGS::ABOVE_LOW_BALANCE;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XGetBannerList(uint32_t buffer_ptr) {
  // Called on startup of blades dashboard v1888 to v2858
  // Address: 92433DA8

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  GET_BANNER_LIST_REQUEST* banner_list_request_ptr =
      unmarshaller.DeserializeReinterpret<GET_BANNER_LIST_REQUEST>();

  if (!banner_list_request_ptr) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  GET_BANNER_LIST_RESPONSE* banner_list_results_ptr =
      unmarshaller.Results<GET_BANNER_LIST_RESPONSE>();

  // Blades requests the list again once it has expired.
  banner_list_results_ptr->expires = std::numeric_limits<int64_t>::max();
  banner_list_results_ptr->banner_count_total = 5;
  banner_list_results_ptr->banner_count = 0;
  banner_list_results_ptr->banner_list = 0;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XGetBannerListHot(uint32_t buffer_ptr) {
  // Blades Dashboard v1888

  // Fixes accessing marketplace Featured Downloads.
  // Address: 92433BB0

  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  GET_BANNER_LIST_REQUEST* banner_list_request =
      unmarshaller.DeserializeReinterpret<GET_BANNER_LIST_REQUEST>();

  if (!banner_list_request) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  GET_BANNER_LIST_RESPONSE* banner_list_results_ptr =
      unmarshaller.Results<GET_BANNER_LIST_RESPONSE>();

  banner_list_results_ptr->banner_count_total = 0;
  banner_list_results_ptr->banner_count = 0;
  banner_list_results_ptr->banner_list = 0;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XOfferingContentEnumerate(uint32_t buffer_ptr) {
  // Blades Dashboard v1888

  // Fixes accessing marketplace sub menus:
  // All New Demos and Trailers
  // More Videos and Downloads
  // Address: 92433FA8

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  CONTENT_ENUMERATE_REQUEST* content_enumerate_request_ptr =
      unmarshaller.DeserializeReinterpret<CONTENT_ENUMERATE_REQUEST>();

  if (!content_enumerate_request_ptr) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  // Results Layout
  // CONTENT_ENUMERATE_RESPONSE[]
  // CONTENT_INFO[]
  // char16_t[] (Content Names)
  CONTENT_ENUMERATE_RESPONSE* content_enumerate_results_ptr =
      unmarshaller.Results<CONTENT_ENUMERATE_RESPONSE>();

  CONTENT_INFO* content_info_ptr =
      reinterpret_cast<CONTENT_INFO*>(content_enumerate_results_ptr + 1);

  uint32_t content_info_address =
      memory_->HostToGuestVirtual(std::to_address(content_info_ptr));

  const std::vector<std::u16string> contents = {
      u"Content 1", u"Content 2", u"Content 3", u"Content 4", u"Content 5"};

  GuestStringWriter content_names(
      memory_,
      reinterpret_cast<char16_t*>(content_info_ptr +
                                  content_enumerate_request_ptr->max_results));

  const uint32_t total_content_count = static_cast<uint32_t>(contents.size());
  uint32_t returned_content_count = 0;

  for (const std::u16string& content_name :
       Paginate(contents, content_enumerate_request_ptr->starting_index,
                content_enumerate_request_ptr->max_results)) {
    const auto [name_address, name_length] = content_names.Write(content_name);

    CONTENT_INFO& content_info = content_info_ptr[returned_content_count++];

    content_info.offer_name = name_address;
    content_info.offer_name_length = name_length;
  }

  content_enumerate_results_ptr->content_total = total_content_count;
  content_enumerate_results_ptr->content_returned = returned_content_count;
  content_enumerate_results_ptr->enumerate_content_info_ptr =
      content_info_address;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XGenresEnumerate(uint32_t buffer_ptr) {
  // Fixes accessing marketplace Game Downloads->All Games->Xbox Live Arcade
  // sub menu.
  // Address: 92434218

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  GENRES_ENUMERATE_REQUEST* genre_enumerate_request_ptr =
      unmarshaller.DeserializeReinterpret<GENRES_ENUMERATE_REQUEST>();

  if (!genre_enumerate_request_ptr) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  // Add max string length?
  const uint32_t total_genre_info_size =
      sizeof(GENRE_INFO) * genre_enumerate_request_ptr->max_count;

  assert_true(unmarshaller.GetAsyncTask().GetXLiveAsyncTask()->results_size >
              total_genre_info_size);

  // Results Layout
  // GENRES_ENUMERATE_RESPONSE[]
  // GENRE_INFO[]
  // char16_t[] (Genres Names)
  GENRES_ENUMERATE_RESPONSE* genre_enumerate_results_ptr =
      unmarshaller.Results<GENRES_ENUMERATE_RESPONSE>();

  GENRE_INFO* genre_info_ptr =
      reinterpret_cast<GENRE_INFO*>(genre_enumerate_results_ptr + 1);

  uint32_t genre_info_address =
      memory_->HostToGuestVirtual(std::to_address(genre_info_ptr));

  const std::vector<std::u16string> genres = {
      u"Action",  u"Adventure", u"Simulation", u"Strategy",
      u"Shooter", u"Sports",    u"Puzzle",     u"RPG",
  };

  GuestStringWriter genre_names(
      memory_, reinterpret_cast<char16_t*>(
                   genre_info_ptr + genre_enumerate_request_ptr->max_count));

  const uint32_t total_genres_count = static_cast<uint32_t>(genres.size());
  uint32_t returned_genres_count = 0;

  for (const std::u16string& genre_name :
       Paginate(genres, genre_enumerate_request_ptr->start_index,
                genre_enumerate_request_ptr->max_count)) {
    const auto [name_address, name_length] = genre_names.Write(genre_name);

    GENRE_INFO& genre_info = genre_info_ptr[returned_genres_count++];

    genre_info.localized_genre_name = name_address;
    genre_info.localized_genre_length = name_length;
  }

  genre_enumerate_results_ptr->geners_total = total_genres_count;
  genre_enumerate_results_ptr->geners_returned = returned_genres_count;
  genre_enumerate_results_ptr->enumerate_genre_info_ptr = genre_info_address;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XEnumerateTitlesByFilter(uint32_t buffer_ptr) {
  // Blades Dashboard v1888

  // Fixes accessing marketplace Game Downloads.
  // Address: 92434468

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  ENUMERATE_TITLES_BY_FILTER* enumerate_titles_request_ptr =
      unmarshaller.DeserializeReinterpret<ENUMERATE_TITLES_BY_FILTER>();

  if (!enumerate_titles_request_ptr) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  const uint32_t request_type = enumerate_titles_request_ptr->request_flags;

  std::string enumerate_flags = "";

  if (request_type &
      static_cast<uint32_t>(ENUMERATE_TITLES_BY_FILTER_FLAGS::Played)) {
    enumerate_flags.append("Played, ");
  }

  if (request_type &
      static_cast<uint32_t>(ENUMERATE_TITLES_BY_FILTER_FLAGS::New)) {
    enumerate_flags.append("New, ");
  }

  if (request_type == 0) {
    enumerate_flags.append("Alphabetically Sort, ");
  }

  XELOGI("{}:: Requesting: {}", __func__, enumerate_flags);

  // Results Layout
  // ENUMERATE_TITLES_BY_FILTER_RESPONSE[]
  // ENUMERATE_TITLES_INFO[]
  // char16_t[] (Title Names)
  ENUMERATE_TITLES_BY_FILTER_RESPONSE* enumerate_titles_results_ptr =
      unmarshaller.Results<ENUMERATE_TITLES_BY_FILTER_RESPONSE>();

  ENUMERATE_TITLES_INFO* title_info_ptr =
      reinterpret_cast<ENUMERATE_TITLES_INFO*>(enumerate_titles_results_ptr +
                                               1);

  // Add max string length?
  const uint32_t enumerate_titles_info_size =
      sizeof(ENUMERATE_TITLES_INFO) * enumerate_titles_request_ptr->max_count;

  assert_true(unmarshaller.GetAsyncTask().GetXLiveAsyncTask()->results_size >
              enumerate_titles_info_size);

  uint32_t title_info_address =
      memory_->HostToGuestVirtual(std::to_address(title_info_ptr));

  uint32_t total_titles_count = 0;
  uint32_t returned_titles_count = 0;

  if (enumerate_titles_request_ptr->request_flags &
      static_cast<uint16_t>(ENUMERATE_TITLES_BY_FILTER_FLAGS::Played)) {
    const std::vector<TitleInfo> played_titles =
        kernel_state_->xam_state()->user_tracker()->GetPlayedTitles(
            enumerate_titles_request_ptr->xuid);

    total_titles_count = static_cast<uint32_t>(played_titles.size());

    GuestStringWriter title_names(
        memory_, reinterpret_cast<char16_t*>(
                     title_info_ptr + enumerate_titles_request_ptr->max_count));

    for (const TitleInfo& played_title :
         Paginate(played_titles, enumerate_titles_request_ptr->start_index,
                  enumerate_titles_request_ptr->max_count)) {
      const auto [name_address, name_length] =
          title_names.Write(played_title.title_name);

      ENUMERATE_TITLES_INFO& title_info =
          title_info_ptr[returned_titles_count++];

      title_info.title_id = played_title.id;
      title_info.played = true;
      title_info.title_name = name_address;
      title_info.title_name_length = name_length;
    }
  }

  enumerate_titles_results_ptr->total_titles_count = total_titles_count;
  enumerate_titles_results_ptr->titles_returned = returned_titles_count;
  enumerate_titles_results_ptr->enumerate_title_info_ptr = title_info_address;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XOfferingSubscriptionEnumerate(uint32_t buffer_ptr) {
  // Fixes accessing marketplace Memberships.
  // Address: 924346C0

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  SUBSCRIPTION_ENUMERATE_REQUEST* subscription_enumerate_ptr =
      unmarshaller.DeserializeReinterpret<SUBSCRIPTION_ENUMERATE_REQUEST>();

  if (!subscription_enumerate_ptr) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  const uint32_t request_type = subscription_enumerate_ptr->request_flags;

  std::string enumerate_flags = "";

  if (request_type & static_cast<uint32_t>(SUBSCRIPTION_ENUMERATE_FLAGS::New)) {
    enumerate_flags.append("New, ");
  }

  if (request_type &
      static_cast<uint32_t>(SUBSCRIPTION_ENUMERATE_FLAGS::Renewals)) {
    enumerate_flags.append("Renewals, ");
  }

  if (request_type &
      static_cast<uint32_t>(SUBSCRIPTION_ENUMERATE_FLAGS::Current)) {
    enumerate_flags.append("Current, ");
  }

  if (request_type &
      static_cast<uint32_t>(SUBSCRIPTION_ENUMERATE_FLAGS::Expired)) {
    enumerate_flags.append("Expired, ");
  }

  if (request_type &
      static_cast<uint32_t>(SUBSCRIPTION_ENUMERATE_FLAGS::Suspended)) {
    enumerate_flags.append("Suspended, ");
  }

  XELOGI("{}:: Requesting: {}", __func__, enumerate_flags);

  // Add max string length?
  const uint32_t subscription_info_size =
      sizeof(SUBSCRIPTION_INFO) * subscription_enumerate_ptr->max_results;

  assert_true(unmarshaller.GetAsyncTask().GetXLiveAsyncTask()->results_size >
              subscription_info_size);

  SUBSCRIPTION_ENUMERATE_RESPONSE* subscription_enumerate_results_ptr =
      unmarshaller.Results<SUBSCRIPTION_ENUMERATE_RESPONSE>();

  SUBSCRIPTION_INFO* subscriptions_info_ptr =
      reinterpret_cast<SUBSCRIPTION_INFO*>(subscription_enumerate_results_ptr +
                                           1);

  uint32_t subscriptions_info_address =
      memory_->HostToGuestVirtual(std::to_address(subscriptions_info_ptr));

  const std::vector<std::u16string> memberships = {
      u"Premium Xenia Canary",
      u"Premium Lite Xenia Canary",
  };

  GuestStringWriter offer_names(
      memory_,
      reinterpret_cast<char16_t*>(subscriptions_info_ptr +
                                  subscription_enumerate_ptr->max_results));

  const uint32_t total_membership_count =
      static_cast<uint32_t>(memberships.size());
  uint32_t returned_membership_count = 0;

  for (const std::u16string& membership :
       Paginate(memberships, subscription_enumerate_ptr->starting_index,
                subscription_enumerate_ptr->max_results)) {
    const auto [name_address, name_length] = offer_names.Write(membership);

    SUBSCRIPTION_INFO& subscription_info =
        subscriptions_info_ptr[returned_membership_count];

    subscription_info.offer_id =
        subscription_enumerate_ptr->starting_index + returned_membership_count;
    subscription_info.offer_name = name_address;
    subscription_info.offer_name_length = name_length;

    returned_membership_count++;
  }

  subscription_enumerate_results_ptr->offers_total = total_membership_count;
  subscription_enumerate_results_ptr->offers_returned =
      returned_membership_count;
  subscription_enumerate_results_ptr->subscription_info_ptr =
      subscriptions_info_address;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XUserValidateAvatarManifest(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  X_HRESULT deserialize_result = unmarshaller.Deserialize();

  if (deserialize_result) {
    return deserialize_result;
  }

  X_VALIDATE_AVATAR_MANIFEST_RESULT* validate_avatar_manifest =
      unmarshaller.Results<X_VALIDATE_AVATAR_MANIFEST_RESULT>();

  if (!validate_avatar_manifest) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  validate_avatar_manifest->ValidationResult = true;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XUpdateAccessTimes(uint32_t buffer_ptr) {
  // Blades Dashboard v1888
  // More Videos and Downloads

  XLIVEBASE_UPDATE_ACCESS_TIMES* data_ptr =
      memory_->TranslateVirtual<XLIVEBASE_UPDATE_ACCESS_TIMES*>(buffer_ptr);

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XMessageEnumerate(uint32_t buffer_ptr,
                                          uint32_t buffer_length) {
  // Blades Dashboard v1888

  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 3);

  XLIVEBASE_MESSAGES_ENUMERATOR* entry =
      memory_->TranslateVirtual<XLIVEBASE_MESSAGES_ENUMERATOR*>(buffer_length);

  uint64_t xuid = xe::load_and_swap<uint64_t>(memory_->TranslateVirtual(
      static_cast<uint32_t>(entry->xuid.argument_value_ptr)));

  const uint32_t messages_count_address =
      static_cast<uint32_t>(entry->messages_count_ptr.argument_value_ptr);
  const uint32_t message_summaries_address =
      static_cast<uint32_t>(entry->message_summaries_ptr.argument_value_ptr);

  if (!messages_count_address) {
    return X_E_INVALIDARG;
  }

  auto messages_count =
      memory_->TranslateVirtual<xe::be<uint32_t>*>(messages_count_address);
  const uint32_t max_messages = *messages_count;

  *messages_count = 0;

  if (!message_summaries_address || max_messages > X_MAX_MESSAGE_SUMMARIES) {
    return X_E_INVALIDARG;
  }

  memory_->Zero(message_summaries_address,
                max_messages * sizeof(X_MESSAGE_SUMMARY));

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XPresenceGetState(uint32_t buffer_ptr,
                                          uint32_t buffer_length) {
  // Blades Dashboard v1888

  if (!buffer_ptr || !buffer_length) {
    return X_E_INVALIDARG;
  }

  XLivebaseAsyncTask async_task(kernel_state_, buffer_ptr);

  const X_ARGUMENT_LIST* args_list =
      memory_->TranslateVirtual<X_ARGUMENT_LIST*>(buffer_length);

  assert_false(args_list->argument_count != 3);

  const XLIVEBASE_PRESENCE_GET_STATE* entry =
      memory_->TranslateVirtual<XLIVEBASE_PRESENCE_GET_STATE*>(buffer_length);

  uint64_t xuid = xe::load_and_swap<uint64_t>(memory_->TranslateVirtual(
      static_cast<uint32_t>(entry->xuid.argument_value_ptr)));
  auto state_flags_ptr = memory_->TranslateVirtual<xe::be<uint32_t>*>(
      static_cast<uint32_t>(entry->state_flags_ptr.argument_value_ptr));
  auto session_id_ptr = memory_->TranslateVirtual<XNKID*>(
      static_cast<uint32_t>(entry->session_id_ptr.argument_value_ptr));

  *state_flags_ptr = 0;
  *session_id_ptr = {};

  const auto user_profile =
      kernel_state_->xam_state()->GetUserProfileLive(xuid);

  if (!user_profile || !user_profile->IsSignedInToLive()) {
    return X_E_INVALIDARG;
  }

  *state_flags_ptr = X_ONLINE_FRIENDSTATE_FLAG_ONLINE;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XOnlineCallWebService(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XLIVEBASE_WEBSERVICETASK_CALL* data =
      memory_->TranslateVirtual<XLIVEBASE_WEBSERVICETASK_CALL*>(buffer_ptr);

  if (data->http_status_code_ptr) {
    xe::be<uint32_t>* http_status_code =
        memory_->TranslateVirtual<xe::be<uint32_t>*>(
            data->http_status_code_ptr);

    *http_status_code = HTTP_STATUS_CODE::HTTP_OK;
  }

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XOnlineGetWebServiceTaskBufferSize(
    uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  XLIVEBASE_WEBSERVICETASK_GETBUFFERSIZE* get_buffer_size =
      memory_->TranslateVirtual<XLIVEBASE_WEBSERVICETASK_GETBUFFERSIZE*>(
          buffer_ptr);

  if (!get_buffer_size->task_buffer_size_ptr) {
    return X_E_INVALIDARG;
  }

  xe::be<uint32_t>* task_buffer_size =
      memory_->TranslateVirtual<xe::be<uint32_t>*>(
          get_buffer_size->task_buffer_size_ptr);

  *task_buffer_size = X_WEBSERVICETASK_MIN_BUFFER_SIZE;

  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XPassportGetMemberName(uint32_t buffer_ptr) {
  if (!buffer_ptr) {
    return X_E_INVALIDARG;
  }

  GenericUnmarshaller unmarshaller(kernel_state_, buffer_ptr);

  XPASSPORT_MEMBERS_NAME* members =
      unmarshaller.DeserializeReinterpret<XPASSPORT_MEMBERS_NAME>();

  if (!members) {
    return X_E_INVALIDARG;
  }

  unmarshaller.ZeroResults();

  PASSPORT_GET_MEMBER_NAME_RESPONSE* results_ptr =
      unmarshaller.Results<PASSPORT_GET_MEMBER_NAME_RESPONSE>();

  return X_E_SUCCESS;
}

#pragma region XStoragePathHelpers

X_STORAGE_FACILITY XLiveBaseApp::GetStorageFacilityTypeFromGuestServerPath(
    const std::string server_path) const {
  if (server_path.starts_with("//xestats")) {
    return X_STORAGE_FACILITY::FACILITY_GAME_CLIP;
  }

  if (server_path.starts_with("//title")) {
    return X_STORAGE_FACILITY::FACILITY_PER_TITLE;
  }

  if (server_path.starts_with("//tuser")) {
    return X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE;
  }

  // TODO:
  // Avatar Editor custom gamerpics
  // avatar/u:0009000000000000/avatarpic-l.png

  return X_STORAGE_FACILITY::FACILITY_INVALID;
}

std::optional<std::smatch> XLiveBaseApp::ParseGuestServerPath(
    const std::string& server_path) const {
  std::optional<std::smatch> match = std::nullopt;
  std::regex pattern;

  switch (GetStorageFacilityTypeFromGuestServerPath(server_path)) {
    case X_STORAGE_FACILITY::FACILITY_GAME_CLIP: {
      // //xestats/u:0009000000000000/ffffffff/00000000
      pattern = std::regex(R"(^//xestats/u:(.{16})/(.{8})/(.*)$)");
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_TITLE: {
      const std::string prefix = "//title/t:";

      if (xe_strncasecmp(server_path.c_str(), prefix.c_str(), prefix.size()) ==
          0) {
        // //title/t:ffffffff/File.bin
        // Blades uses a different path so use different pattern.
        pattern = std::regex(R"(^//title/t:(.{8})/(.*)$)");
      } else {
        // //title.ffffffff/t:ffffffff/File.bin
        pattern = std::regex(R"(^//title.(.{8})/t:(.{8})/(.*)$)");
      }
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE: {
      // //tuser.ffffffff/u:0009000000000000/ffffffff/File.bin
      pattern = std::regex(R"(^//tuser.(.{8})/u:(.{16})/(.{8})/(.*)$)");
    } break;
    case X_STORAGE_FACILITY::FACILITY_INVALID:
    default:
      break;
  }

  std::smatch matches;
  if (std::regex_search(server_path, matches, pattern)) {
    match = matches;
  }

  return match;
}

std::string XLiveBaseApp::ConvertGuestServerPathToHostServerPath(
    const std::string server_path) const {
  std::string host_server_path;

  const std::optional<std::smatch> parsed_guest_path =
      ParseGuestServerPath(server_path);

  if (!parsed_guest_path.has_value()) {
    return host_server_path;
  }

  const std::smatch matches = parsed_guest_path.value();

  switch (GetStorageFacilityTypeFromGuestServerPath(server_path)) {
    case X_STORAGE_FACILITY::FACILITY_GAME_CLIP: {
      if (matches.size() != 4) {
        return "";
      }

      const uint64_t xuid =
          xe::string_util::from_string<uint64_t>(matches[1].str(), true);
      const uint32_t title_id =
          xe::string_util::from_string<uint32_t>(matches[2].str(), true);
      const uint32_t leadereboard_id =
          xe::string_util::from_string<uint32_t>(matches[3].str(), true);

      host_server_path = fmt::format("clips/title/{:08X}/{:016X}/{:08X}",
                                     title_id, xuid, leadereboard_id);
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_TITLE: {
      if (matches.size() != 4 && matches.size() != 3) {
        return "";
      }

      uint32_t title_id_1 = 0;
      uint32_t title_id_2 = 0;
      std::string filename;

      title_id_1 =
          xe::string_util::from_string<uint32_t>(matches[1].str(), true);

      if (matches.size() == 3) {
        filename = matches[2].str();
      }

      if (matches.size() == 4) {
        title_id_2 =
            xe::string_util::from_string<uint32_t>(matches[2].str(), true);
        filename = matches[3].str();
      }

      host_server_path = fmt::format("title/{:08X}/{}", title_id_1, filename);
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE: {
      if (matches.size() != 5) {
        return "";
      }

      const uint32_t title_id_1 =
          xe::string_util::from_string<uint32_t>(matches[1].str(), true);
      const uint64_t xuid =
          xe::string_util::from_string<uint64_t>(matches[2].str(), true);
      const uint32_t title_id_2 =
          xe::string_util::from_string<uint32_t>(matches[3].str(), true);
      const std::string filename = matches[4].str();

      host_server_path = fmt::format("user/{:016X}/title/{:08X}/{}", xuid,
                                     title_id_1, filename);
    } break;
    case X_STORAGE_FACILITY::FACILITY_INVALID:
    default:
      break;
  }

  return host_server_path;
}

std::string XLiveBaseApp::ConvertGuestServerPathToHostSymlinkPath(
    const std::string server_path) const {
  const std::string host_server_path =
      ConvertGuestServerPathToHostServerPath(server_path);

  const std::string symlink_path =
      std::format("{}{}", xstorage_symboliclink,
                  utf8::fix_path_separators(host_server_path));

  return symlink_path;
}

X_STORAGE_FACILITY XLiveBaseApp::GetStorageFacilityTypeFromHostServerPath(
    const std::string server_path) const {
  if (server_path.starts_with("xstorage/clip")) {
    return X_STORAGE_FACILITY::FACILITY_GAME_CLIP;
  }

  if (server_path.starts_with("xstorage/title")) {
    return X_STORAGE_FACILITY::FACILITY_PER_TITLE;
  }

  if (server_path.starts_with("xstorage/user")) {
    return X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE;
  }

  return X_STORAGE_FACILITY::FACILITY_INVALID;
}

std::optional<std::smatch> XLiveBaseApp::ParseHostServerPath(
    const std::string& server_path) const {
  std::optional<std::smatch> match = std::nullopt;
  std::regex pattern;

  switch (GetStorageFacilityTypeFromHostServerPath(server_path)) {
    case X_STORAGE_FACILITY::FACILITY_GAME_CLIP: {
      // xstorage/clips/title/FFFFFFFF/0009000000000000/00000000
      pattern = std::regex(R"(^xstorage/clips/title/(.{8})/(.{16})/(.*)$)");
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_TITLE: {
      // xstorage/title/FFFFFFFF/File.bin
      pattern = std::regex(R"(^xstorage/title/(.{8})/(.*)$)");
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE: {
      // xstorage/user/0009000000000000/title/FFFFFFFF/File.bin
      pattern = std::regex(R"(^xstorage/user/(.{16})/title/(.{8})/(.*)$)");
    } break;
    case X_STORAGE_FACILITY::FACILITY_INVALID:
    default:
      break;
  }

  std::smatch matches;
  if (std::regex_search(server_path, matches, pattern)) {
    match = matches;
  }

  return match;
}

std::string XLiveBaseApp::ConvertHostServerPathToGuestServerPath(
    const std::string server_path) const {
  std::string guest_server_path;

  const std::optional<std::smatch> parsed_guest_path =
      ParseHostServerPath(server_path);

  if (!parsed_guest_path.has_value()) {
    return guest_server_path;
  }

  const std::smatch matches = parsed_guest_path.value();

  switch (GetStorageFacilityTypeFromHostServerPath(server_path)) {
    case X_STORAGE_FACILITY::FACILITY_GAME_CLIP: {
      const uint32_t title_id =
          xe::string_util::from_string<uint32_t>(matches[1].str(), true);
      const uint64_t xuid =
          xe::string_util::from_string<uint64_t>(matches[2].str(), true);
      const uint32_t view_id =
          xe::string_util::from_string<uint32_t>(matches[3].str(), true);

      guest_server_path = fmt::format("//xestats/u:{:016x}/{:08x}/{:08x}", xuid,
                                      title_id, view_id);
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_TITLE: {
      const uint32_t title_id =
          xe::string_util::from_string<uint32_t>(matches[1].str(), true);
      const std::string filename = matches[2].str();

      guest_server_path = fmt::format("//title.{:08x}/t:{:08x}/{}", title_id,
                                      title_id, filename);
    } break;
    case X_STORAGE_FACILITY::FACILITY_PER_USER_TITLE: {
      const uint64_t xuid =
          xe::string_util::from_string<uint64_t>(matches[1].str(), true);
      const uint32_t title_id =
          xe::string_util::from_string<uint32_t>(matches[2].str(), true);
      const std::string filename = matches[3].str();

      guest_server_path = fmt::format("//tuser.{:08x}/u:{:016x}/{:08x}/{}",
                                      title_id, xuid, title_id, filename);
    } break;
    case X_STORAGE_FACILITY::FACILITY_INVALID:
    default:
      break;
  }

  return guest_server_path;
}

#pragma endregion

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe
