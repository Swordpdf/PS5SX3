// RPCS3-PS5 launcher ("the shelf"): a worker thread with a stack of a size of our choosing (std::thread takes the system's
// default, which on the console is not what a picture decoder should be trusted with).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <pthread.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <utility>

namespace shelf
{
	class worker_thread
	{
	public:
		worker_thread() = default;
		~worker_thread() { join(); }

		worker_thread(const worker_thread&) = delete;
		worker_thread& operator=(const worker_thread&) = delete;

		// Runs fn on a new thread. False when the system would not make one (fn does not run).
		bool start(std::function<void()> fn, size_t stack_bytes = 2u << 20)
		{
			join();

			auto* task = new std::function<void()>(std::move(fn));
			pthread_attr_t attr;
			pthread_attr_init(&attr);
			pthread_attr_setstacksize(&attr, stack_bytes);
			const int result = pthread_create(&m_thread, &attr, &worker_thread::entry, task);
			pthread_attr_destroy(&attr);

			if (result != 0)
			{
				delete task;
				return false;
			}

			m_joinable = true;
			return true;
		}

		bool joinable() const { return m_joinable; }

		void join()
		{
			if (m_joinable)
			{
				pthread_join(m_thread, nullptr);
				m_joinable = false;
			}
		}

	private:
		static void* entry(void* arg)
		{
			const std::unique_ptr<std::function<void()>> task(static_cast<std::function<void()>*>(arg));
			(*task)();
			return nullptr;
		}

		pthread_t m_thread{};
		bool m_joinable = false;
	};
}
