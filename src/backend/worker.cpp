#include "backend/worker.hpp"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <list>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#include <sys/eventfd.h>
#include <unistd.h>

#include "utils/log.hpp"

using namespace std;
using namespace std::chrono_literals;

namespace {

constexpr auto k_idle_timeout{1s};

using Jobs = list<unique_ptr<Worker::Job> >;

int event_fd{-1};

// Guards the lists and is_running. Jobs move between lists by splicing, so the worker never allocates.
mutex                  guard;
condition_variable_any wake;
Jobs                   pending;
Jobs                   done;
bool                   is_running{};

// Last, so that it is joined before anything it uses is destroyed.
jthread worker;

void notify_main() {
	constexpr uint64_t k_one{1};
	static_cast<void>(!write(event_fd, &k_one, sizeof(k_one)));
}

void work(const stop_token& token) {
	Jobs        current{};
	unique_lock lock{guard};
	while(wake.wait_for(lock, token, k_idle_timeout, [] { return !pending.empty(); }) && !token.stop_requested()) {
		current.splice(current.begin(), pending, pending.begin());
		lock.unlock();
		current.front()->run();
		lock.lock();
		done.splice(done.end(), current);
		notify_main();
	}
	is_running = false;
	notify_main(); // to be joined
}

}

namespace Worker {

void post(unique_ptr<Job> job) {
	if(event_fd == -1) {
		event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
		if(event_fd == -1)
			Log::fatal("Worker: eventfd failed: {}", strerror(errno));
	}

	bool should_start{};
	{
		const lock_guard lock{guard};
		pending.push_back(std::move(job));
		should_start = !exchange(is_running, true);
	}
	if(should_start)
		worker = jthread{work};
	else
		wake.notify_one();
}

int get_fd() {
	return event_fd;
}

void process() {
	uint64_t count{};
	static_cast<void>(!read(event_fd, &count, sizeof(count)));

	Jobs finished{};
	bool has_ended{};
	{
		const lock_guard lock{guard};
		finished.swap(done);
		has_ended = !is_running;
	}
	if(has_ended && worker.joinable())
		worker.join();
	for(const auto& job : finished)
		job->finish();
}

void stop() {
	worker = {}; // requests a stop and joins
	pending.clear();
	done.clear();
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
}

}
