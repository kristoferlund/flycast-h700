#include "types.h"
#include "sh4_if.h"
#include "sh4_sched.h"
#include "serialize.h"

#include <algorithm>
#include <vector>

//sh4 scheduler

/*

	register handler
	request callback at time

	single fire events only

	sh4_sched_register(id)
	sh4_sched_request(id, in_cycles)

	sh4_sched_now()

*/
struct sched_list
{
	sh4_sched_callback* cb;
	void *arg;
	int tag;
	int start;
};

static u64 sh4_sched_ffb;
static std::vector<sched_list> sch_list;
// End time of each callback or -1 if not scheduled. Kept together since they are all scanned by every tick.
constexpr size_t MAX_CALLBACKS = 32;
struct EndTimes
{
	alignas(16) int v[MAX_CALLBACKS];
	EndTimes() { std::fill(std::begin(v), std::end(v), -1); }
	int& operator[](size_t i) { return v[i]; }
};
static EndTimes sch_end;
static bool sh4_sched_pending;
static bool sh4_sched_ticking;

static u32 sh4_sched_now();

static u32 sh4_sched_remaining(int id, u32 reference)
{
	const int end = sch_end[id];
	if (end != -1)
		return end - reference;
	else
		return -1;
}

void sh4_sched_ffts()
{
	u32 diff = -1;

	const u32 now = sh4_sched_now();
	// Unused entries are never scheduled: use whole vectors
	const size_t count = std::min((sch_list.size() + 3) & ~(size_t)3, MAX_CALLBACKS);
	for (size_t i = 0; i < count; i++)
	{
		const u32 end = sch_end.v[i];
		const u32 remaining = end == (u32)-1 ? (u32)-1 : end - now;
		diff = std::min(diff, remaining);
	}

	sh4_sched_ffb -= Sh4cntx.sh4_sched_next;

	sh4_sched_pending = diff != (u32)-1;
	if (sh4_sched_pending)
		Sh4cntx.sh4_sched_next = diff;
	else
		Sh4cntx.sh4_sched_next = SH4_MAIN_CLOCK;

	sh4_sched_ffb += Sh4cntx.sh4_sched_next;
}

int sh4_sched_register(int tag, sh4_sched_callback* ssc, void *arg)
{
	sched_list t{ ssc, arg, tag, -1 };
	for (sched_list& sched : sch_list)
		if (sched.cb == nullptr)
		{
			sched = t;
			sch_end[&sched - &sch_list[0]] = -1;
			return &sched - &sch_list[0];
		}

	verify(sch_list.size() < MAX_CALLBACKS);
	sch_end[sch_list.size()] = -1;
	sch_list.push_back(t);

	return sch_list.size() - 1;
}

void sh4_sched_unregister(int id)
{
	if (id == -1)
		return;
	verify(id < (int)sch_list.size());
	sch_end[id] = -1;
	if (id == (int)sch_list.size() - 1)
		sch_list.resize(sch_list.size() - 1);
	else
		sch_list[id].cb = nullptr;
	sh4_sched_ffts();
}

/*
	Return current cycle count, in 32 bits (wraps after 21 dreamcast seconds)
*/
static u32 sh4_sched_now()
{
	return sh4_sched_ffb - Sh4cntx.sh4_sched_next;
}

/*
	Return current cycle count, in 64 bits (effectively never wraps)
*/
u64 sh4_sched_now64()
{
	return sh4_sched_ffb - Sh4cntx.sh4_sched_next;
}

void sh4_sched_request(int id, int cycles)
{
	verify(cycles == -1 || (cycles >= 0 && cycles <= SH4_MAIN_CLOCK));

	sched_list& sched = sch_list[id];
	sched.start = sh4_sched_now();

	int end = -1;
	if (cycles != -1)
	{
		end = sched.start + cycles;
		if (end == -1)
			end++;
	}
	sch_end[id] = end;

	// Otherwise done at the end of the tick. The current time doesn't depend on it.
	if (!sh4_sched_ticking)
		sh4_sched_ffts();
}

bool sh4_sched_is_scheduled(int id)
{
	return sch_end[id] != -1;
}

/* Returns how much time has passed for this callback */
static int sh4_sched_elapsed(int id)
{
	sched_list& sched = sch_list[id];
	if (sch_end[id] != -1)
	{
		int rv = sh4_sched_now() - sched.start;
		sched.start = sh4_sched_now();
		return rv;
	}
	else
		return -1;
}

static void handle_cb(int id)
{
	const sched_list& sched = sch_list[id];
	int remain = sch_end[id] - sched.start;
	int elapsd = sh4_sched_elapsed(id);
	int jitter = elapsd - remain;

	sch_end[id] = -1;
	int re_sch = sched.cb(sched.tag, remain, jitter, sched.arg);

	if (re_sch > 0)
		sh4_sched_request(id, std::max(0, re_sch - jitter));
}

void sh4_sched_tick(int cycles)
{
	if (Sh4cntx.sh4_sched_next >= 0)
		return;

	// Look for the next callback only once, when done or if a callback throws
	struct Ticking
	{
		Ticking() { sh4_sched_ticking = true; }
		~Ticking() {
			sh4_sched_ticking = false;
			sh4_sched_ffts();
		}
	} ticking;

	u32 fztime = sh4_sched_now() - cycles;
	if (sh4_sched_pending)
	{
		for (size_t id = 0; id < sch_list.size(); id++)
		{
			int remaining = sh4_sched_remaining(id, fztime);
			if (remaining >= 0 && remaining <= cycles)
				handle_cb(id);
		}
	}
}

void sh4_sched_reset(bool hard)
{
	if (hard)
	{
		sh4_sched_ffb = 0;
		sh4_sched_pending = false;
		for (sched_list& sched : sch_list)
			sched.start = -1;
		sch_end = {};
		Sh4cntx.sh4_sched_next = 0;
	}
}

void sh4_sched_serialize(Serializer& ser, int id)
{
	ser << sch_list[id].tag;
	ser << sch_list[id].start;
	ser << sch_end[id];
}

void sh4_sched_deserialize(Deserializer& deser, int id)
{
	deser >> sch_list[id].tag;
	deser >> sch_list[id].start;
	deser >> sch_end[id];
}

// FIXME modules should save their scheduling data so that it doesn't depend on their scheduler id
namespace aica
{
// hw/aica/aica.cpp
extern int aica_schid;
extern int rtc_schid;
// hw/aica/aica_if.cpp
extern int dma_sched_id;
}
// hw/gdrom/gdromv3.cpp
extern int gdrom_schid;
// hw/maple/maple_if.cpp
extern int maple_schid;
// hw/pvr/spg.cpp
extern int render_end_schid;
extern int vblank_schid;
// hw/sh4/modules/tmu.cpp
extern int tmu_sched[3];

void sh4_sched_serialize(Serializer& ser)
{
	ser << sh4_sched_ffb;

	sh4_sched_serialize(ser, aica::aica_schid);
	sh4_sched_serialize(ser, aica::rtc_schid);
	sh4_sched_serialize(ser, gdrom_schid);
	sh4_sched_serialize(ser, maple_schid);
	sh4_sched_serialize(ser, aica::dma_sched_id);
	sh4_sched_serialize(ser, render_end_schid);
	sh4_sched_serialize(ser, vblank_schid);
}

void sh4_sched_deserialize(Deserializer& deser)
{
	deser >> sh4_sched_ffb;

	if (deser.version() >= Deserializer::V19 && deser.version() <= Deserializer::V31)
		deser.skip<u32>();		// sh4_sched_next_id

	sh4_sched_deserialize(deser, aica::aica_schid);
	sh4_sched_deserialize(deser, aica::rtc_schid);
	sh4_sched_deserialize(deser, gdrom_schid);
	sh4_sched_deserialize(deser, maple_schid);
	sh4_sched_deserialize(deser, aica::dma_sched_id);
	if (deser.version() < Deserializer::V58) {
		for (int id : tmu_sched)
			sh4_sched_deserialize(deser, id);
	}
	sh4_sched_deserialize(deser, render_end_schid);
	sh4_sched_deserialize(deser, vblank_schid);
}
