#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <systemd/sd-bus.h>
#include <xkbcommon/xkbcommon.h>

#include "backend/shortcuts/backend.hpp"
#include "utils/log.hpp"

using namespace std;

// KDE's global shortcut service, which runs inside KWin.

namespace {

using Shortcuts::Detail::Events;
using Shortcuts::Detail::k_tag;
using Shortcuts::Detail::Keys;
using Shortcuts::Detail::Modifier;

constexpr const char* k_service{"org.kde.kglobalaccel"};
constexpr const char* k_path{"/kglobalaccel"};
constexpr const char* k_iface{"org.kde.KGlobalAccel"};
constexpr const char* k_component_iface{"org.kde.kglobalaccel.Component"};
constexpr const char* k_component{"tide-island"};
constexpr const char* k_friendly_name{"Tide Island"};
// The service does not save actions with this prefix to the user's shortcuts.
constexpr string_view k_action_prefix{"_k_session:"};

constexpr uint32_t k_set_present{2};
constexpr uint32_t k_no_autoloading{4}; // take the keys given, not those of an earlier run
constexpr uint64_t k_call_timeout_us{1'000'000};

// Values of Qt::KeyboardModifier and Qt::Key.
constexpr array<pair<Modifier, uint32_t>, 4> k_qt_modifiers{{
	{Modifier::Shift, 0x02000000},
	{Modifier::Ctrl, 0x04000000},
	{Modifier::Alt, 0x08000000},
	{Modifier::Super, 0x10000000},
}};

constexpr array<pair<xkb_keysym_t, uint32_t>, 16> k_qt_keys{{
	{XKB_KEY_Escape, 0x01000000},
	{XKB_KEY_Tab, 0x01000001},
	{XKB_KEY_BackSpace, 0x01000003},
	{XKB_KEY_Return, 0x01000004},
	{XKB_KEY_KP_Enter, 0x01000005},
	{XKB_KEY_Insert, 0x01000006},
	{XKB_KEY_Delete, 0x01000007},
	{XKB_KEY_Print, 0x01000009},
	{XKB_KEY_Home, 0x01000010},
	{XKB_KEY_End, 0x01000011},
	{XKB_KEY_Left, 0x01000012},
	{XKB_KEY_Up, 0x01000013},
	{XKB_KEY_Right, 0x01000014},
	{XKB_KEY_Down, 0x01000015},
	{XKB_KEY_Page_Up, 0x01000016},
	{XKB_KEY_Page_Down, 0x01000017},
}};
constexpr uint32_t k_qt_f1{0x01000030};
constexpr uint32_t k_qt_keypad{0x20000000};

// KWin takes SHIFT + 1 as "!" without the modifier; the pairs are those of a US layout.
constexpr string_view k_plain_characters{R"(1234567890-=[]\;',./`)"};
constexpr string_view k_shifted_characters{R"(!@#$%^&*()_+{}|:"<>?~)"};

sd_bus*          bus{};
vector<uint32_t> pressed{};

// Returns the Qt key combination, or 0 for a key without a known one.
uint32_t to_qt(Keys keys) {
	uint32_t key{};
	if(const auto it{ranges::find(k_qt_keys, keys.keysym, &pair<xkb_keysym_t, uint32_t>::first)}; it != k_qt_keys.end())
		key = it->second;
	else if(keys.keysym >= XKB_KEY_F1 && keys.keysym <= XKB_KEY_F35)
		key = k_qt_f1 + (keys.keysym - XKB_KEY_F1);
	else
		key = xkb_keysym_to_utf32(xkb_keysym_to_upper(keys.keysym));
	if(key == 0)
		return 0;

	if(keys.keysym >= XKB_KEY_KP_Space && keys.keysym <= XKB_KEY_KP_Equal)
		key |= k_qt_keypad;
	else if(const size_t i{k_plain_characters.find(static_cast<char>(key))};
		keys.modmask & Modifier::Shift && key < 0x80 && i != string_view::npos) {
		key = static_cast<uint8_t>(k_shifted_characters[i]);
		keys.modmask &= ~uint32_t{Modifier::Shift};
	}
	for(const auto& [modifier, flag] : k_qt_modifiers)
		if(keys.modmask & modifier)
			key |= flag;
	return key;
}

string get_action(uint32_t id) {
	return format("{}{}", k_action_prefix, id);
}

template<typename... Args>
bool call(const char* method, sd_bus_message** reply, const char* types, Args... args) {
	sd_bus_error error{};
	const int    r{sd_bus_call_method(bus, k_service, k_path, k_iface, method, &error, reply, types, args...)};
	if(r < 0)
		Log::logger(Log::LogLevel::Warning,
			"{}: KDE's {} failed: {}",
			k_tag,
			method,
			error.message ? error.message : strerror(-r));
	sd_bus_error_free(&error);
	return r >= 0;
}

int on_pressed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* component{};
	const char* action{};
	if(sd_bus_message_read(m, "ss", &component, &action) < 0 || string_view{component} != k_component)
		return 0;
	string_view name{action};
	if(!name.starts_with(k_action_prefix))
		return 0;
	name.remove_prefix(k_action_prefix.size());
	uint32_t id{};
	if(from_chars(name.data(), name.data() + name.size(), id).ec == errc{})
		pressed.push_back(id);
	return 0;
}

// Those of a run that was killed still hold their keys.
void remove_leftovers() {
	sd_bus_message* reply{};
	const char*     component{};
	// Fails when there never was a run.
	if(sd_bus_call_method(bus, k_service, k_path, k_iface, "getComponent", nullptr, &reply, "s", k_component) >= 0 &&
		sd_bus_message_read(reply, "o", &component) >= 0) {
		char** actions{};
		if(sd_bus_message * names{}; sd_bus_call_method(bus,
										 k_service,
										 component,
										 k_component_iface,
										 "shortcutNames",
										 nullptr,
										 &names,
										 "") >= 0) {
			sd_bus_message_read_strv(names, &actions);
			sd_bus_message_unref(names);
		}
		for(char** action{actions}; action && *action; ++action) {
			call("unregister", nullptr, "ss", k_component, *action);
			free(*action);
		}
		free(actions);
	}
	sd_bus_message_unref(reply);
}

void disconnect() {
	bus = sd_bus_flush_close_unref(bus);
	vector<uint32_t>{}.swap(pressed);
}

bool connect() {
	int r{sd_bus_open_user(&bus)};
	if(r >= 0)
		r = sd_bus_set_method_call_timeout(bus, k_call_timeout_us);
	if(r >= 0)
		r = sd_bus_match_signal(bus,
			nullptr,
			k_service,
			nullptr,
			k_component_iface,
			"globalShortcutPressed",
			on_pressed,
			nullptr);
	if(r >= 0) {
		remove_leftovers();
		return true;
	}
	Log::logger(Log::LogLevel::Warning, "{}: cannot use the session bus: {}", k_tag, strerror(-r));
	disconnect();
	return false;
}

int get_fd() {
	return sd_bus_get_fd(bus);
}

Events read_events() {
	int r{};
	while((r = sd_bus_process(bus, nullptr)) > 0) {
	}
	return {.pressed = exchange(pressed, {}), .is_closed = r < 0};
}

// The service lets several actions share keys, so whether they are free has to be asked.
bool is_free(uint32_t qt_keys) {
	sd_bus_message* reply{};
	if(!call("globalShortcutAvailable", &reply, "(ai)s", 4, qt_keys, 0, 0, 0, k_component))
		return false;
	int       is_available{};
	const int r{sd_bus_message_read(reply, "b", &is_available)};
	sd_bus_message_unref(reply);
	return r >= 0 && is_available;
}

bool add(uint32_t id, const Keys& keys) {
	const uint32_t qt_keys{to_qt(keys)};
	const string   name{to_string(keys)};
	if(qt_keys == 0 || !is_free(qt_keys)) {
		Log::logger(Log::LogLevel::Warning,
			"{}: {} is {} KDE",
			k_tag,
			name,
			qt_keys == 0 ? "unknown to" : "already used in");
		return false;
	}
	const string action{get_action(id)};
	return call("doRegister", nullptr, "as", 4, k_component, action.c_str(), k_friendly_name, name.c_str()) &&
		call("setShortcutKeys",
			nullptr,
			"asa(ai)u",
			4,
			k_component,
			action.c_str(),
			k_friendly_name,
			name.c_str(),
			1,
			4,
			qt_keys,
			0,
			0,
			0,
			k_set_present | k_no_autoloading);
}

void remove(uint32_t id, const Keys&) {
	static_cast<void>(call("unregister", nullptr, "ss", k_component, get_action(id).c_str()));
}

constexpr Shortcuts::Detail::Backend k_backend{
	.connect     = connect,
	.disconnect  = disconnect,
	.get_fd      = get_fd,
	.read_events = read_events,
	.add         = add,
	.remove      = remove,
};

}

namespace Shortcuts::Detail {

const Backend& kwin_backend() {
	return k_backend;
}

}
