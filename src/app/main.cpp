#include "app/API.hpp"
#include "app/state_manager.hpp"
#include "backend/control.hpp"
#include "utils/log.hpp"

using namespace std;

int main([[maybe_unused]] int argc, char** argv) {

	if(argc > 1 && string_view{argv[1]} == "--launcher")
		return Control::send("launcher") ? EXIT_SUCCESS : EXIT_FAILURE;

	Api::select_backend(argv);

	print(
		R"_(


    ooooooooooooo  o8o        .o8                 ooooo          oooo                              .o8
    8'   888   `8  `"'       "888                 `888'          `888                             "888
         888      oooo   .oooo888   .ooooo.        888   .oooo.o  888   .oooo.   ooo. .oo.    .oooo888
         888      `888  d88' `888  d88' `88b       888  d88(  "8  888  `P  )88b  `888P"Y88b  d88' `888
         888       888  888   888  888ooo888       888  `"Y88b.   888   .oP"888   888   888  888   888
         888       888  888   888  888    .o       888  o.  )88b  888  d8(  888   888   888  888   888
        o888o     o888o `Y8bod88P" `Y8bod8P'      o888o 8""888P' o888o `Y888""8o o888o o888o `Y8bod88P"

)_");

	frame_logger(Log::LogLevel::Debug,
		"This build was compiled in debug mode.",
		"Performance may be reduced and additional debug output may appear.",
		"Run this command to switch to release version",
		"cmake --preset release-gcc",
		"cmake --build --preset release-gcc",
		"./build/release-gcc/tide-island-new"
		);

	Api::select_for_wayland();

	Api::init();

	StateManager::init();
	StateManager::collapse();

	Api::run();
	Api::shutdown();
	return 0;
}
