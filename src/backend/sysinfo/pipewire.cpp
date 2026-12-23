#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <pipewire/device.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/utils/json.h>
#include <sys/epoll.h>

#include "backend/sysinfo/source.hpp"
#include "backend/timer.hpp"
#include "utils/log.hpp"

using namespace std;

using namespace std::chrono_literals;

namespace {

struct Sink {
	uint32_t id_{};
	string   name_{};
};

constexpr size_t k_max_channels{64};

// BlueZ queues every volume and waits for the headset to answer each one, so faster writes only pile up.
constexpr auto k_bluetooth_write_interval{100ms};

// Hardware volume belongs to the card's active route; writing the node alone would bypass the mixer and
// not be remembered by the session manager. Bound only while the volume is being controlled.
struct Card {
	pw_device*      proxy_{};
	spa_hook        hook_{};
	int             sync_{};
	bool            is_ready_{}; // the routes known so far are complete
	optional<int>   route_{};
	optional<float> pending_{};
};

pw_loop*     loop{};
pw_context*  context{};
pw_core*     core{};
pw_registry* registry{};
pw_metadata* metadata{};
pw_node*     node{};

spa_hook core_hook{};
spa_hook registry_hook{};
spa_hook metadata_hook{};
spa_hook node_hook{};

uint32_t metadata_id{SPA_ID_INVALID};
uint32_t node_id{SPA_ID_INVALID};

vector<Sink>              sinks{};
string                    default_sink{};
optional<SysInfo::Volume> current{};
bool                      has_pending_change{};
bool                      is_lost{};

Card                         card{};
uint32_t                     card_id{SPA_ID_INVALID};
int                          profile_device{-1};
array<float, k_max_channels> balance{}; // each channel relative to the loudest
uint32_t                     channel_count{};

bool               is_bluetooth{};
optional<float>    pending_volume{}; // latest level asked for since the last write
Timer::EventHandle write_timer{};

void set_volume(optional<SysInfo::Volume> v) {
	if(current == v)
		return;
	current            = v;
	has_pending_change = true;
}

void on_node_param(void*, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param) {
	if(id != SPA_PARAM_Props || !param || !spa_pod_is_object_type(param, SPA_TYPE_OBJECT_Props))
		return;

	array<float, k_max_channels> vols{};
	uint32_t                     n{};
	bool                         is_muted{current && current->is_muted_};

	const auto*         obj{reinterpret_cast<const spa_pod_object*>(param)};
	const spa_pod_prop* prop{};
	SPA_POD_OBJECT_FOREACH(obj, prop) {
		if(prop->key == SPA_PROP_channelVolumes)
			n = spa_pod_copy_array(&prop->value, SPA_TYPE_Float, vols.data(), vols.size());
		else if(prop->key == SPA_PROP_mute)
			spa_pod_get_bool(&prop->value, &is_muted);
	}
	// Nodes may emit several Props objects; only the one carrying volumes matters.
	if(n == 0)
		return;
	const float peak{*max_element(vols.begin(), vols.begin() + n)};
	// Silence says nothing about the balance, so the last audible one is kept.
	if(peak > 0.f || n != channel_count)
		for(uint32_t i{}; i < n; ++i)
			balance[i] = peak > 0.f ? vols[i] / peak : 1.f;
	channel_count = n;
	set_volume(SysInfo::Volume{.level_ = cbrt(peak), .is_muted_ = is_muted});
}

template<typename T>
void read_prop(const spa_dict* props, const char* key, T& out) {
	if(const char* v{spa_dict_lookup(props, key)})
		from_chars(v, v + strlen(v), out);
}

void on_node_info(void*, const pw_node_info* info) {
	if(!(info->change_mask & PW_NODE_CHANGE_MASK_PROPS) || !info->props)
		return;
	read_prop(info->props, PW_KEY_DEVICE_ID, card_id);
	read_prop(info->props, "card.profile.device", profile_device);
	const char* const api{spa_dict_lookup(info->props, PW_KEY_DEVICE_API)};
	is_bluetooth = api && strcmp(api, "bluez5") == 0;
}

const pw_node_events k_node_events{[] {
	pw_node_events e{};
	e.version = PW_VERSION_NODE_EVENTS;
	e.info    = on_node_info;
	e.param   = on_node_param;
	return e;
}()};

void add_volume_props(spa_pod_builder& b, float level) {
	array<float, k_max_channels> vols{};
	const float                  peak{level * level * level};
	ranges::transform(balance, vols.begin(), [peak](float share) { return share * peak; });

	spa_pod_frame frame{};
	spa_pod_builder_push_object(&b, &frame, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	if(level > 0.f) {
		spa_pod_builder_prop(&b, SPA_PROP_mute, 0);
		spa_pod_builder_bool(&b, false);
	}
	spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0);
	spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, channel_count, vols.data());
	spa_pod_builder_pop(&b, &frame);
}

void write_volume(float level) {
	alignas(8) array<uint8_t, 1024> buf{};
	spa_pod_builder                 b{};
	spa_pod_builder_init(&b, buf.data(), buf.size());

	if(!card.route_) {
		add_volume_props(b, level);
		pw_node_set_param(node, SPA_PARAM_Props, 0, reinterpret_cast<const spa_pod*>(buf.data()));
		return;
	}

	spa_pod_frame frame{};
	spa_pod_builder_push_object(&b, &frame, SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
	spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_index, 0);
	spa_pod_builder_int(&b, *card.route_);
	spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_device, 0);
	spa_pod_builder_int(&b, profile_device);
	spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
	add_volume_props(b, level);
	spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_save, 0);
	spa_pod_builder_bool(&b, true);
	spa_pod_builder_pop(&b, &frame);
	pw_device_set_param(card.proxy_, SPA_PARAM_Route, 0, reinterpret_cast<const spa_pod*>(buf.data()));
}

void on_write_timer() {
	write_timer = {};
	if(const auto level{exchange(pending_volume, nullopt)})
		SysInfo::Pipewire::set_volume(*level);
}

void send_volume(float level) {
	write_volume(level);
	if(is_bluetooth)
		write_timer = Timer::push(k_bluetooth_write_interval, on_write_timer, 0.f);
}

void on_card_param(void*, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param) {
	if(id != SPA_PARAM_Route || !param || !spa_pod_is_object_type(param, SPA_TYPE_OBJECT_ParamRoute))
		return;
	int                 index{-1};
	int                 device{-1};
	const auto*         obj{reinterpret_cast<const spa_pod_object*>(param)};
	const spa_pod_prop* prop{};
	SPA_POD_OBJECT_FOREACH(obj, prop) {
		if(prop->key == SPA_PARAM_ROUTE_index)
			spa_pod_get_int(&prop->value, &index);
		else if(prop->key == SPA_PARAM_ROUTE_device)
			spa_pod_get_int(&prop->value, &device);
	}
	if(index >= 0 && device == profile_device)
		card.route_ = index;
}

const pw_device_events k_card_events{
	.version = PW_VERSION_DEVICE_EVENTS,
	.info    = nullptr,
	.param   = on_card_param,
};

void bind_card() {
	card.proxy_ = static_cast<pw_device*>(
		pw_registry_bind(registry, card_id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0));
	if(!card.proxy_)
		return;
	pw_device_add_listener(card.proxy_, &card.hook_, &k_card_events, nullptr);
	array<uint32_t, 1> ids{SPA_PARAM_Route};
	pw_device_subscribe_params(card.proxy_, ids.data(), ids.size());
	card.sync_ = pw_core_sync(core, PW_ID_CORE, 0);
}

void unbind_card() {
	if(card.proxy_) {
		spa_hook_remove(&card.hook_);
		pw_proxy_destroy(reinterpret_cast<pw_proxy*>(card.proxy_));
	}
	card = {};
}

void unbind_node() {
	// A level meant for this sink must not reach the next one.
	Timer::cancel(write_timer);
	write_timer = {};
	pending_volume.reset();
	is_bluetooth = false;
	unbind_card();
	card_id        = SPA_ID_INVALID;
	profile_device = -1;
	if(!node)
		return;
	spa_hook_remove(&node_hook);
	pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node));
	node    = nullptr;
	node_id = SPA_ID_INVALID;
}

void rebind_node() {
	const auto it{ranges::find(sinks, default_sink, &Sink::name_)};
	const auto id{it == sinks.end() ? SPA_ID_INVALID : it->id_};
	if(id == node_id)
		return;
	unbind_node();
	if(id == SPA_ID_INVALID) {
		set_volume(nullopt);
		return;
	}
	node = static_cast<pw_node*>(pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
	if(!node)
		return;
	node_id = id;
	pw_node_add_listener(node, &node_hook, &k_node_events, nullptr);
	array<uint32_t, 1> ids{SPA_PARAM_Props};
	pw_node_subscribe_params(node, ids.data(), ids.size());
}

int on_metadata_property(void*, uint32_t subject, const char* key, const char*, const char* value) {
	if(subject != PW_ID_CORE || (key && strcmp(key, "default.audio.sink") != 0))
		return 0;
	// value is JSON: { "name": "alsa_output..." }
	array<char, 256> name{};
	if(!value || spa_json_str_object_find(value, strlen(value), "name", name.data(), name.size()) <= 0)
		name[0] = '\0';
	default_sink = name.data();
	rebind_node();
	return 0;
}

const pw_metadata_events k_metadata_events{
	.version  = PW_VERSION_METADATA_EVENTS,
	.property = on_metadata_property,
};

void on_global(void*, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
	if(!props)
		return;
	if(strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
		const char* cls{spa_dict_lookup(props, PW_KEY_MEDIA_CLASS)};
		const char* name{spa_dict_lookup(props, PW_KEY_NODE_NAME)};
		if(!cls || !name || strcmp(cls, "Audio/Sink") != 0)
			return;
		sinks.push_back({id, name});
		if(default_sink == name)
			rebind_node();
	} else if(strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && !metadata) {
		const char* name{spa_dict_lookup(props, PW_KEY_METADATA_NAME)};
		if(!name || strcmp(name, "default") != 0)
			return;
		metadata = static_cast<pw_metadata*>(
			pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, 0));
		if(!metadata)
			return;
		metadata_id = id;
		pw_metadata_add_listener(metadata, &metadata_hook, &k_metadata_events, nullptr);
	}
}

void on_global_remove(void*, uint32_t id) {
	erase_if(sinks, [id](const Sink& s) { return s.id_ == id; });
	if(id == card_id) {
		unbind_card();
		card_id = SPA_ID_INVALID;
	}
	if(id == node_id)
		rebind_node();
	if(id == metadata_id) {
		spa_hook_remove(&metadata_hook);
		pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata));
		metadata    = nullptr;
		metadata_id = SPA_ID_INVALID;
	}
}

const pw_registry_events k_registry_events{
	.version       = PW_VERSION_REGISTRY_EVENTS,
	.global        = on_global,
	.global_remove = on_global_remove,
};

void on_core_error(void*, uint32_t id, int, int res, const char* message) {
	Log::logger(Log::LogLevel::Warning, "SysInfo: PipeWire error id={} res={} message=\"{}\"", id, res, message);
	if(id == PW_ID_CORE && res == -EPIPE)
		is_lost = true;
}

void on_core_done(void*, uint32_t id, int seq) {
	if(id != PW_ID_CORE || !card.proxy_ || card.is_ready_ || seq != card.sync_)
		return;
	card.is_ready_ = true;
	if(const auto level{exchange(card.pending_, nullopt)})
		send_volume(*level);
}

const pw_core_events k_core_events{[] {
	pw_core_events e{};
	e.version = PW_VERSION_CORE_EVENTS;
	e.done    = on_core_done;
	e.error   = on_core_error;
	return e;
}()};

void disconnect() {
	unbind_node();
	if(metadata) {
		spa_hook_remove(&metadata_hook);
		pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata));
		metadata = nullptr;
	}
	if(registry) {
		spa_hook_remove(&registry_hook);
		pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
		registry = nullptr;
	}
	if(core) {
		spa_hook_remove(&core_hook);
		pw_core_disconnect(core);
		core = nullptr;
	}
	metadata_id = SPA_ID_INVALID;
	sinks.clear();
	default_sink.clear();
	set_volume(nullopt);
}

bool connect() {
	core = pw_context_connect(context, nullptr, 0);
	if(!core)
		return false;
	pw_core_add_listener(core, &core_hook, &k_core_events, nullptr);
	registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(registry, &registry_hook, &k_registry_events, nullptr);
	return true;
}

void schedule_reconnect();

void try_reconnect() {
	if(!context || core)
		return;
	if(connect())
		Log::logger(Log::LogLevel::Debug, "SysInfo: PipeWire reconnected");
	else
		schedule_reconnect();
}

void schedule_reconnect() {
	Timer::push(2s, try_reconnect, 0.f);
}

}

namespace SysInfo::Pipewire {

void init() {
	pw_init(nullptr, nullptr);
	loop = pw_loop_new(nullptr);
	if(!loop)
		return;
	// Only the protocol and metadata marshalling are needed; the rest of client.conf
	// (rt, client-node, adapter, ...) would just cost memory.
	context = pw_context_new(loop,
		pw_properties_new("module.rt",
			"false",
			"module.client-node",
			"false",
			"module.client-device",
			"false",
			"module.adapter",
			"false",
			"module.session-manager",
			"false",
			nullptr),
		0);
	if(!context) {
		shutdown();
		return;
	}
	pw_loop_enter(loop);
	if(!Detail::watch(pw_loop_get_fd(loop), Detail::Tag::Pipewire, EPOLLIN)) {
		shutdown();
		return;
	}
	if(!connect()) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: PipeWire unavailable, retrying");
		schedule_reconnect();
	}
}

void shutdown() {
	disconnect();
	if(context)
		pw_context_destroy(context);
	if(loop) {
		Detail::unwatch(pw_loop_get_fd(loop));
		pw_loop_leave(loop);
		pw_loop_destroy(loop);
	}
	context = nullptr;
	loop    = nullptr;
	current.reset();
	pw_deinit();
}

bool dispatch() {
	if(!loop)
		return false;
	has_pending_change = false;
	pw_loop_iterate(loop, 0);
	// Proxies cannot be torn down from inside their own callbacks.
	if(is_lost) {
		is_lost = false;
		disconnect();
		schedule_reconnect();
	}
	return has_pending_change;
}

pw_loop* get_loop() {
	return loop;
}

optional<Volume> get_volume() {
	return current;
}

void set_volume(float level) {
	if(!node || !current)
		return;
	level = max(level, 0.f);
	if(Timer::is_pending(write_timer)) {
		pending_volume = level;
		return;
	}
	if(card_id != SPA_ID_INVALID && profile_device >= 0) {
		if(!card.proxy_)
			bind_card();
		if(card.proxy_ && !card.is_ready_) {
			card.pending_ = level;
			return;
		}
	}
	send_volume(level);
}

void release_control() {
	Timer::cancel(write_timer);
	write_timer = {};
	if(const auto level{exchange(pending_volume, nullopt)})
		write_volume(*level);
	unbind_card();
}

}
