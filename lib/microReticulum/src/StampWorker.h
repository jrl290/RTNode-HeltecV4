// Runs stamp searches (Stamps.h) without holding up the radio, TCP or
// Bluetooth (RETICULUM_BEHAVIOUR.md §10.5). On an ESP32 they run in a task of
// their own on core 0, below everything else there, and loop() stays on
// core 1. Elsewhere loop() gives them a slice per pass.
//
// There are two jobs. A path request's stamp goes first; an announce's
// stamp, which takes minutes, uses the time in between and keeps its place.

#ifndef RNS_STAMP_WORKER_H
#define RNS_STAMP_WORKER_H

#include "Stamps.h"

namespace RNS { namespace Stamps { namespace Worker {

enum Job : uint8_t { PATH_REQUEST = 0, ANNOUNCE = 1 };

// Starts a search for a stamp worth target over material, counting up from
// start. Replaces any search the job had.
void begin(Job job, const uint8_t* material, size_t material_size, const uint8_t start[STAMP_SIZE], const Target& target);

// Stops the job's search. A stamp it found meanwhile is thrown away.
void cancel(Job job);

// True while the job searches or holds a stamp not yet taken.
bool busy(Job job);

// True once the job's stamp is found: copies it and the number of tries out,
// and the job is free again.
bool take(Job job, uint8_t stamp[STAMP_SIZE], uint64_t& tries);

// Tries so far in the job's current search.
uint64_t tries(Job job);

// Called from every loop() pass. Searches for a slice of time where there is
// no task for it.
void loop();

} } }

#endif
