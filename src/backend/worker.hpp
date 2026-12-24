#pragma once

#include <memory>

namespace Worker {

/// @brief Work computed off the main thread. Created, finished and destroyed on the main thread.
struct Job {
	Job() = default;

	Job(const Job&) = delete;

	Job& operator=(const Job&) = delete;

	virtual ~Job() = default;

	/// @brief Runs on the worker thread; may only touch the job's own data.
	virtual void run() = 0;

	/// @brief Runs on the main thread after run().
	virtual void finish() = 0;
};

/// @brief Queues a job; jobs run one at a time, in order. The thread starts on demand and ends when idle.
void post(std::unique_ptr<Job> job);

/// @brief Returns the descriptor to poll with POLLIN, or -1 before the first job.
[[nodiscard]] int get_fd();

/// @brief Finishes the jobs that are done.
void process();

/// @brief Waits for the running job, then drops every job without finishing it.
void stop();

}
