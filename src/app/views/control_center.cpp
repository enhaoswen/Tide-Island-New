#include "control_center.hpp"

namespace {

Object::Context* context{};
Object::Handle   root{};

ControlCenter::Fonts fonts{};

void (*on_wifi_clicked)();

void (*on_bt_clicked)();

}

void ControlCenter::start(Object::Context& ctx, Object::Handle page, Fonts arg_fonts, Callbacks callbacks) {
	context = &ctx;
	root    = page;
	fonts   = arg_fonts;

	auto [wifi, bt] = callbacks;
	on_wifi_clicked = wifi;
	on_bt_clicked   = bt;
}
