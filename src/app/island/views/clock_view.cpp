#include "app/island/views/clock_view.hpp"

#include <chrono>
#include <optional>
#include <string>

#include "app/API.hpp"
#include "app/island/views/widgets.hpp"
#include "backend/timer.hpp"
#include "graphics/text.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

Object::Context*     context{};
optional<Text::Font> font{};
Object::Handle       time_text{};
Timer::EventHandle   next_tick{};
bool                 is_running{};
string               last{};

void update() {
	string const time{Widgets::format_time()};
	if(time != last) {
		last = time;
		context->text(time_text).set_text(time);
	}
}

void schedule_next_tick();

void on_tick() {
	next_tick = {};
	if(!is_running)
		return;
	update();
	schedule_next_tick();
}

void schedule_next_tick() {
	if(Timer::is_pending(next_tick))
		return;

	using namespace chrono;
	const auto now{system_clock::now()};
	const auto next{floor<minutes>(now) + minutes{1}};
	next_tick = Api::push_event(duration_cast<microseconds>(next - now), on_tick, 0);
}

}

namespace ClockView {
void start(Object::Context& ctx, Object::Handle bg, std::source_location location) {
	if(!bg) {
		Log::logger(Log::LogLevel::Error, "{}:{}: Invalid root", location.file_name(), location.line());
		return;
	}

	stop();

	context = &ctx;
	font.emplace(Widgets::k_font_family, 18, Text::Weight::Bold);

	time_text = ctx.create_text(bg, {});
	ctx.text(time_text).set_font(*font).set_color(Color::k_white);

	Object::LayoutData layout{};
	layout.align_   = Object::Alignment::Center;
	layout.justify_ = Object::Justify::Center;
	ctx.set_layout(bg, layout);

	last       = {};
	is_running = true;
	update();
	schedule_next_tick();
}

// Inlined into start(), GCC wrongly reports the font as uninitialized.
[[gnu::noinline]] void stop() {
	is_running = false;
	Api::cancel_event(next_tick);
	next_tick = {};
	if(time_text) {
		context->destroy(time_text);
		time_text = {};
	}
	font.reset();
}

bool is_alive() {
	return is_running;
}

void shutdown() {
	stop();
}

}
