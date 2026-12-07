#include "StampWorker.h"

#include <cstring>

#ifdef ARDUINO
#include <Arduino.h>
#else
#include <chrono>
#endif

#if defined(ESP32)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#define STAMP_WORKER_TASK 1
#else
#define STAMP_WORKER_TASK 0
#endif

namespace RNS { namespace Stamps { namespace Worker {

namespace {

enum State : uint8_t { IDLE, SEARCHING, FOUND };

// What a job was asked for and what it found. The searching side reads and
// writes it under the lock; generation tells it the job was replaced or
// cancelled while it searched.
struct Slot {
	uint8_t material[MAX_MATERIAL_SIZE] = {0};
	size_t material_size = 0;
	uint8_t start[STAMP_SIZE] = {0};
	Target target = {{0}};
	uint32_t generation = 0;
	State state = IDLE;
	uint8_t stamp[STAMP_SIZE] = {0};
	uint64_t tries = 0;
};

// The searching side's own state for a job, kept between passes so an
// announce search goes on where it stopped when a path request comes first.
struct Running {
	Search search;
	uint32_t generation = 0;
	bool started = false;
};

Slot slots[2];
Running running[2];

// Tries in one pass of the task, between looks at which job comes first.
const uint32_t TASK_PASS = 2048;
// Without the task: tries between looks at the clock, and the time a loop()
// pass gives the search.
const uint32_t SLICE_PASS = 64;
const uint32_t SLICE_US = 2000;

#if STAMP_WORKER_TASK
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t task = nullptr;
bool task_failed = false;
#define STAMP_LOCK() portENTER_CRITICAL(&lock)
#define STAMP_UNLOCK() portEXIT_CRITICAL(&lock)
#else
#define STAMP_LOCK()
#define STAMP_UNLOCK()
#endif

uint32_t now_us() {
#ifdef ARDUINO
	return micros();
#else
	return (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

// Up to count tries on the first job with a search to do. False when no job
// has one.
bool work(uint32_t count) {
	int job = -1;
	uint8_t material[MAX_MATERIAL_SIZE];
	size_t material_size = 0;
	uint8_t start[STAMP_SIZE];
	Target target = {{0}};
	uint32_t generation = 0;
	bool fresh = false;

	STAMP_LOCK();
	for (int j = PATH_REQUEST; j <= ANNOUNCE; j++) {
		if (slots[j].state == SEARCHING) { job = j; break; }
	}
	if (job >= 0) {
		const Slot& slot = slots[job];
		generation = slot.generation;
		fresh = !running[job].started || running[job].generation != generation;
		if (fresh) {
			memcpy(material, slot.material, slot.material_size);
			material_size = slot.material_size;
			memcpy(start, slot.start, STAMP_SIZE);
			target = slot.target;
		}
	}
	STAMP_UNLOCK();
	if (job < 0) { return false; }

	Running& run = running[job];
	if (fresh) {
		run.search.begin(material, material_size, start, target);
		run.generation = generation;
		run.started = true;
	}
	bool found = run.search.run(count);

	STAMP_LOCK();
	Slot& slot = slots[job];
	if (slot.generation == generation && slot.state == SEARCHING) {
		slot.tries = run.search.tries();
		if (found) {
			memcpy(slot.stamp, run.search.stamp(), STAMP_SIZE);
			slot.state = FOUND;
		}
	}
	STAMP_UNLOCK();
	return true;
}

#if STAMP_WORKER_TASK
void task_main(void*) {
	for (;;) {
		if (!work(TASK_PASS)) {
			ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
			continue;
		}
		// Lets core 0's idle task run, which the task watchdog checks on.
		vTaskDelay(1);
	}
}
#endif

}

void begin(Job job, const uint8_t* material, size_t material_size, const uint8_t start[STAMP_SIZE], const Target& target) {
	if (material_size > MAX_MATERIAL_SIZE) { return; }
	STAMP_LOCK();
	Slot& slot = slots[job];
	memcpy(slot.material, material, material_size);
	slot.material_size = material_size;
	memcpy(slot.start, start, STAMP_SIZE);
	slot.target = target;
	slot.generation++;
	slot.tries = 0;
	slot.state = SEARCHING;
	STAMP_UNLOCK();
#if STAMP_WORKER_TASK
	// Priority 1 on core 0: the WiFi, network and Bluetooth tasks there all
	// run above it, and loop() has core 1. If the task cannot be made,
	// loop() searches in slices instead.
	if (!task && !task_failed) {
		if (xTaskCreatePinnedToCore(task_main, "stamps", 4096, nullptr, 1, &task, 0) != pdPASS) {
			task = nullptr;
			task_failed = true;
		}
	}
	if (task) { xTaskNotifyGive(task); }
#endif
}

void cancel(Job job) {
	STAMP_LOCK();
	slots[job].generation++;
	slots[job].state = IDLE;
	STAMP_UNLOCK();
}

bool busy(Job job) {
	STAMP_LOCK();
	bool result = slots[job].state != IDLE;
	STAMP_UNLOCK();
	return result;
}

bool take(Job job, uint8_t stamp[STAMP_SIZE], uint64_t& tries) {
	STAMP_LOCK();
	Slot& slot = slots[job];
	bool found = slot.state == FOUND;
	if (found) {
		memcpy(stamp, slot.stamp, STAMP_SIZE);
		tries = slot.tries;
		slot.state = IDLE;
	}
	STAMP_UNLOCK();
	return found;
}

uint64_t tries(Job job) {
	STAMP_LOCK();
	uint64_t result = slots[job].tries;
	STAMP_UNLOCK();
	return result;
}

void loop() {
#if STAMP_WORKER_TASK
	if (task) { return; }
#endif
	uint32_t start = now_us();
	while ((uint32_t)(now_us() - start) < SLICE_US && work(SLICE_PASS)) {}
}

} } }
