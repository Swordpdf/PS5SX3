#pragma once

#include "util/types.hpp"
#include "Emu/Cell/Modules/sceNp.h"
#include "rpcn_client.h"

namespace np
{
	std::string ip_to_string(u32 addr);
	std::string ether_to_string(const std::array<u8, 6>& ether);
	bool validate_communication_id(const SceNpCommunicationId& com_id);
	std::string communication_id_to_string(const SceNpCommunicationId& communicationId);
	std::optional<SceNpCommunicationId> string_to_communication_id(std::string_view str);

	void string_to_npid(std::string_view str, SceNpId& npid);
	std::string npid_to_string(const SceNpId& npid);
	void string_to_online_name(std::string_view str, SceNpOnlineName& online_name);
	void string_to_avatar_url(std::string_view str, SceNpAvatarUrl& avatar_url);
	void strings_to_userinfo(std::string_view npid, std::string_view online_name, std::string_view avatar_url, SceNpUserInfo& user_info);

	template <typename T>
	void onlinedata_to_presencedetails(const rpcn::friend_online_data& data, bool same_context, T& details);

	bool is_valid_npid(const SceNpId& npid);

	// RPCS3-PS5 (PS5SX3 2026-11-22, AI-assisted): other players as they go into the log.
	// PS5SX3's logs are shared in public channels, so on PS5 an ID or name becomes a short tag
	// (the same player keeps the same tag for the whole run; a new random salt every run, so a tag
	// can't be looked up), an address only says what kind it is and a message only its length.
	// Other builds print the real values, as before.
	std::string log_npid(const SceNpId& npid);
	std::string log_name(std::string_view name);
	std::string log_ip(u32 addr);
	std::string log_text(std::string_view text);
	bool is_same_npid(const SceNpId& npid_1, const SceNpId& npid_2);
}
