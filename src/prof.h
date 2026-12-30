// Reticle - optional timing of the overlay's work, for the CI footprint check only.
//
// Built in only with -DRETICLE_PROFILE (tests/build-tests.sh makes dist/Reticle-profile.exe that way);
// the released Reticle.exe has none of it. Every 10 seconds the profile build writes one "profile:" line
// to reticle.log: how often each step ran and the time it took, plus Reticle's own CPU time.
#pragma once
#include "common.h"

#ifdef RETICLE_PROFILE
#include <atomic>
namespace prof {
enum Slot { Tick, Snap, Panel, Draw, Ulw, Sensors, Busy, Etw, Skip, DrawRows, DrawGraph, DrawEnd, kSlots };
void Add(Slot s, int64_t qpcTicks);
int64_t Now();
void MaybeReport();   // main thread, once a second
struct Scope {
    Slot s; int64_t t0;
    explicit Scope(Slot slot) : s(slot), t0(Now()) {}
    ~Scope() { Add(s, Now() - t0); }
};
}
#define PROF_CAT2(a, b) a##b
#define PROF_CAT(a, b) PROF_CAT2(a, b)
#define PROF(slot) prof::Scope PROF_CAT(prof_scope_, __LINE__)(prof::slot)
#define PROF_COUNT(slot) prof::Add(prof::slot, 0)
#define PROF_REPORT() prof::MaybeReport()
#else
#define PROF(slot)
#define PROF_COUNT(slot)
#define PROF_REPORT()
#endif
