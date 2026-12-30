/*
 * The charge temperature cutoff (charge_guard.c) on a host.
 *
 * What this proves: the limits, the hysteresis, the hold, that either
 * sensor alone can stop charging, and that no reading means no charging.
 * What it does not: that the CD pin stops the charger, or how far the dies
 * lag the cell -- only a board and a thermocouple can say that.
 */

#include "charge_guard.h"
#include "sim.h"

#define NONE	CHARGE_GUARD_NONE
#define HOT	(CONFIG_RING_CHARGE_HOT_C * 100)
#define COLD	(CONFIG_RING_CHARGE_COLD_C * 100)
#define HYST	CHARGE_GUARD_HYST_C100
#define HOLD	CHARGE_GUARD_HOLD_MS

static void test_limits(void)
{
	charge_guard_init();
	CHECK(charge_guard_update(2500, 2600, 0), "room temperature charges");
	CHECK(charge_guard_update(HOT - 1, NONE, 2000), "just under hot charges");
	CHECK(!charge_guard_update(HOT, NONE, 4000), "hot limit stops");

	charge_guard_init();
	CHECK(charge_guard_update(COLD + 1, NONE, 0), "just over cold charges");
	CHECK(!charge_guard_update(COLD, NONE, 2000), "cold limit stops");
	charge_guard_init();
	CHECK(!charge_guard_update(-500, NONE, 0), "below zero stops");
}

static void test_either_sensor(void)
{
	charge_guard_init();
	CHECK(!charge_guard_update(2500, HOT, 0), "hot PPG alone stops");
	charge_guard_init();
	CHECK(!charge_guard_update(HOT, 2500, 0), "hot MCU alone stops");
	charge_guard_init();
	CHECK(!charge_guard_update(2500, COLD, 0), "cold PPG alone stops");
	charge_guard_init();
	CHECK(!charge_guard_update(COLD, 2500, 0), "cold MCU alone stops");
	charge_guard_init();
	CHECK(charge_guard_update(NONE, 2500, 0), "PPG alone is enough to run");
	charge_guard_init();
	CHECK(!charge_guard_update(NONE, NONE, 0), "no reading, no charging");
}

static void test_resume(void)
{
	int64_t t = 0;

	charge_guard_init();
	CHECK(!charge_guard_update(HOT, NONE, t), "trips");
	t += 10 * HOLD;
	CHECK(!charge_guard_update(HOT - HYST, NONE, t),
	      "inside the hysteresis stays off however long it takes");
	CHECK(!charge_guard_update(HOT - HYST - 1, NONE, t + HOLD - 1),
	      "cool enough but the hold has not run");
	CHECK(charge_guard_update(HOT - HYST - 1, NONE, t + HOLD),
	      "resumes after the hold");
	CHECK(charge_guard_update(HOT - 1, NONE, t + HOLD + 2000),
	      "full range again once resumed");

	charge_guard_init();
	CHECK(!charge_guard_update(COLD, NONE, 0), "cold trips");
	CHECK(!charge_guard_update(COLD + HYST, NONE, HOLD), "cold hysteresis");
	CHECK(charge_guard_update(COLD + HYST + 1, NONE, 2 * HOLD),
	      "warms up and resumes");
}

/* A reading hovering at the limit must not chatter the charger. */
static void test_no_chatter(void)
{
	bool was = true;
	int changes = 0;

	charge_guard_init();
	for (int i = 0; i < 1800; i++) {
		bool ok = charge_guard_update((int16_t)(HOT + (i % 2 ? 25 : -25)),
					      NONE, i * 2000LL);

		changes += ok != was;
		was = ok;
	}
	CHECK(changes == 1, "an hour at the limit switches once");
}

int main(void)
{
	test_limits();
	test_either_sensor();
	test_resume();
	test_no_chatter();

	return sim_report("charge_guard");
}
