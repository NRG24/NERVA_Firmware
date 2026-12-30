#include "charge_guard.h"

#define HOT_C100	(CONFIG_RING_CHARGE_HOT_C * 100)
#define COLD_C100	(CONFIG_RING_CHARGE_COLD_C * 100)

/* The two resume points must not cross, or a trip could never clear. */
_Static_assert(HOT_C100 - COLD_C100 > 2 * CHARGE_GUARD_HYST_C100,
	       "RING_CHARGE_HOT_C and RING_CHARGE_COLD_C are too close");

static bool tripped;
static int64_t tripped_at;

void charge_guard_init(void)
{
	tripped = false;
	tripped_at = 0;
}

bool charge_guard_update(int16_t mcu_c100, int16_t ppg_c100, int64_t now_ms)
{
	bool have_mcu = mcu_c100 != CHARGE_GUARD_NONE;
	bool have_ppg = ppg_c100 != CHARGE_GUARD_NONE;
	int hottest, coldest;
	int margin = tripped ? CHARGE_GUARD_HYST_C100 : 0;
	bool ok = false;

	if (have_mcu || have_ppg) {
		hottest = have_mcu ? mcu_c100 : ppg_c100;
		coldest = hottest;
		if (have_ppg) {
			hottest = ppg_c100 > hottest ? ppg_c100 : hottest;
			coldest = ppg_c100 < coldest ? ppg_c100 : coldest;
		}
		ok = hottest < HOT_C100 - margin && coldest > COLD_C100 + margin;
	}

	if (!ok) {
		/* Restarted while still out of range: the hold runs from the
		 * last bad reading, not the first.
		 */
		tripped = true;
		tripped_at = now_ms;
	} else if (tripped && now_ms - tripped_at >= CHARGE_GUARD_HOLD_MS) {
		tripped = false;
	}

	return !tripped;
}
