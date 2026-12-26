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
#include "dsp.h"
#include "aica_if.h"
#include "sgc_if.h"
#include "oslib/oslib.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace aica::dsp
{

// Samples per hand-over. Waking up the worker costs the emulation thread about 10 us.
#ifndef DSP_BATCH
#define DSP_BATCH 64
#endif
constexpr u32 BATCH_SIZE = DSP_BATCH;
constexpr u32 QUEUE_SIZE = 256;
static_assert((QUEUE_SIZE & (QUEUE_SIZE - 1)) == 0 && QUEUE_SIZE >= BATCH_SIZE * 2);

static DeferredSample queue[QUEUE_SIZE];
static u32 head;		// next sample to be queued. Only used by the producer

// Number of samples handed over (bits 63:32) and completed (bits 31:0), modulo 2^32.
// The worker owns the DSP state as long as they differ.
static std::atomic<u64> progress;
static u32 submittedCount(u64 p) { return (u32)(p >> 32); }
static u32 completedCount(u64 p) { return (u32)p; }

static std::thread thread;
static std::mutex mutex;
static std::condition_variable wakeUp;
static std::atomic<bool> sleeping;
static std::atomic<bool> stopping;

bool samplesPending;

static void process(u32 from, u32 to)
{
	while (from != to)
	{
		const u32 index = from % QUEUE_SIZE;
		const u32 count = std::min(to - from, QUEUE_SIZE - index);
		sgc::processDeferred(&queue[index], count);
		from += count;
	}
}

static void threadMain()
{
	ThreadName _("Flycast-dsp");
	while (true)
	{
		u64 p = progress.load(std::memory_order_acquire);
		if (submittedCount(p) == completedCount(p))
		{
			std::unique_lock<std::mutex> lock(mutex);
			sleeping = true;
			wakeUp.wait(lock, [&p]() {
				p = progress.load();
				return submittedCount(p) != completedCount(p) || stopping;
			});
			sleeping = false;
			if (submittedCount(p) == completedCount(p))
				break;
		}
#if HOST_CPU == CPU_ARM64 && defined(__GNUC__)
		// The program may have been recompiled by the other thread
		__asm__ volatile ("isb");
#endif
		const u32 from = completedCount(p);
		const u32 to = submittedCount(p);
		process(from, to);
		// Update the lower half only. The upper one may be modified at any time
		while (!progress.compare_exchange_weak(p, (p & ~(u64)0xffffffff) | to, std::memory_order_acq_rel))
			;
	}
}

static void waitWorker(u32 maxPending)
{
	int spins = 0;
	while (true)
	{
		const u64 p = progress.load(std::memory_order_acquire);
		if (submittedCount(p) - completedCount(p) <= maxPending)
			break;
		if (++spins < 200)
		{
#if HOST_CPU == CPU_ARM64 && defined(__GNUC__)
			__asm__ volatile ("yield");
#endif
		}
		else
			std::this_thread::yield();
	}
}

void flush()
{
	const u32 submitted = submittedCount(progress.load(std::memory_order_relaxed));
	const u32 count = head - submitted;
	if (count == 0)
		return;
	if (!thread.joinable())
	{
		stopping = false;
		thread = std::thread(threadMain);
	}
	progress.fetch_add((u64)count << 32);
	if (sleeping)
	{
		std::lock_guard<std::mutex> _(mutex);
		wakeUp.notify_one();
	}
	// Leave enough room for the next batch
	waitWorker(QUEUE_SIZE - BATCH_SIZE);
}

DeferredSample& nextSample()
{
	return queue[head % QUEUE_SIZE];
}

void commit()
{
	head++;
	samplesPending = true;
	if (head - submittedCount(progress.load(std::memory_order_relaxed)) >= BATCH_SIZE)
		flush();
}

void syncPending()
{
	waitWorker(0);
	// The worker is idle: finish the current batch here instead of waking it up
	const u32 submitted = submittedCount(progress.load(std::memory_order_acquire));
	if (head != submitted)
	{
		process(submitted, head);
		progress.store(((u64)head << 32) | head);
	}
	samplesPending = false;
}

void syncRam(u32 addr, u32 size)
{
	if (!samplesPending || size == 0)
		return;
	if (((addr >> 26) & 7) != 0 || ((addr >> 23) & 3) != 1)
		// not aica ram
		return;
	const u32 start = addr & ARAM_MASK;
	// table accesses aren't limited by the ring buffer size
	const u32 dspSize = 0x20000;
	const u32 dspEnd = state.RBP + dspSize;
	if ((start < dspEnd && start + size > state.RBP) || start + ARAM_SIZE < dspEnd)
		sync();
}

void stopThread()
{
	sync();
	if (thread.joinable())
	{
		{
			std::lock_guard<std::mutex> _(mutex);
			stopping = true;
			wakeUp.notify_one();
		}
		thread.join();
	}
}

// Don't terminate the process if it exits without stopping the emulator
static struct ThreadGuard {
	~ThreadGuard() { stopThread(); }
} threadGuard;

} // namespace aica::dsp
