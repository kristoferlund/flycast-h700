/*
	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
/*
	Runs the ARM7 and the mixer on a worker thread, a batch of samples at a time.

	The SH4 rarely looks at the AICA, so the samples are only counted when they are due. A full batch is given to the worker,
	and is finished when the next one is full. All accesses by the SH4 must call catchUp() first, which finishes everything
	that is due.
	Only the AICA interrupt of the SH4 is affected: it's raised at the end of the next batch at the latest. This doesn't
	depend on the speed of the worker, so the emulation stays deterministic.
	Only used with Windows CE games, whose accesses to the sound ram can all be intercepted.
 */
#include "aica.h"
#include "aica_if.h"
#include "sgc_if.h"
#include "cfg/option.h"
#include "hw/arm7/arm7.h"
#include "hw/mem/addrspace.h"
#include "hw/sh4/modules/mmu.h"
#include "oslib/oslib.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace aica
{

constexpr u32 BATCH_SIZE = 32;

bool samplesDue;
bool deferSh4Ints;

static u32 due;				// samples not given to the worker yet
static bool submitted;		// a batch was given to the worker and catchUp() or the next batch hasn't waited for it yet
static u32 untilSector;		// samples until the next CDDA sector is needed

static std::atomic<bool> busy;		// the worker owns the AICA state
static std::thread thread;
static std::mutex mutex;
static std::condition_variable wakeUp;
static bool stopping;

static void codeBarrier()
{
#if HOST_CPU == CPU_ARM64 && defined(__GNUC__)
	// The ARM7 code may have been compiled by the other thread
	__asm__ volatile ("isb");
#endif
}

static void runBatch()
{
	codeBarrier();
	deferSh4Ints = true;
	arm::run(BATCH_SIZE);
	deferSh4Ints = false;
}

static void threadMain()
{
	ThreadName _("Flycast-aica");
	while (true)
	{
		{
			std::unique_lock<std::mutex> lock(mutex);
			wakeUp.wait(lock, []() { return busy.load(std::memory_order_acquire) || stopping; });
			if (!busy)
				break;
		}
		runBatch();
		busy.store(false, std::memory_order_release);
	}
}

static void submitBatch()
{
	submitted = true;
#ifndef AICA_THREAD_TEST
	if (!thread.joinable())
	{
		stopping = false;
		thread = std::thread(threadMain);
	}
	{
		std::lock_guard<std::mutex> _(mutex);
		busy.store(true, std::memory_order_release);
	}
	wakeUp.notify_one();
#endif
}

static void finishBatch()
{
	if (!submitted)
		return;
#ifdef AICA_THREAD_TEST
	// Must give the same result
	runBatch();
#endif
	int spins = 0;
	while (busy.load(std::memory_order_acquire))
	{
		if (++spins < 200)
		{
#if HOST_CPU == CPU_ARM64 && defined(__GNUC__)
			__asm__ volatile ("yield");
#endif
		}
		else
			std::this_thread::yield();
	}
	submitted = false;
	codeBarrier();
	UpdateSh4Ints();
}

void catchUpDue()
{
	finishBatch();
	const u32 count = due;
	// First, because raising an interrupt may end up here
	due = 0;
	samplesDue = false;
	arm::run(count);
}

void sampleDue()
{
	if (!samplesDue)
	{
		// The AICA is idle
		untilSector = sgc::samplesUntilSector();
		if (addrspace::views == nullptr || !mmu_enabled() || !config::ThreadedDSP || config::GGPOEnable || untilSector == 0)
		{
			arm::run(1);
			return;
		}
		samplesDue = true;
	}
	else if (untilSector == 0)
	{
		// The GD-ROM drive belongs to this thread
		catchUpDue();
		arm::run(1);
		return;
	}
	untilSector--;
	if (++due == BATCH_SIZE)
	{
		finishBatch();
		// Unless the interrupt caused an access
		if (due == BATCH_SIZE)
		{
			due = 0;
			submitBatch();
		}
	}
}

void stopThread()
{
	catchUp();
	if (thread.joinable())
	{
		{
			std::lock_guard<std::mutex> _(mutex);
			stopping = true;
		}
		wakeUp.notify_one();
		thread.join();
	}
}

// Don't terminate the process if it exits without stopping the emulator
static struct ThreadGuard
{
	~ThreadGuard()
	{
		if (!thread.joinable())
			return;
		while (busy)
			std::this_thread::yield();
		{
			std::lock_guard<std::mutex> _(mutex);
			stopping = true;
		}
		wakeUp.notify_one();
		thread.join();
	}
} threadGuard;

} // namespace aica
