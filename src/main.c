/*
 * Ring firmware: optical heart rate with motion-gated duty cycling.
 *
 * Board wiring taken from Netlist_New_Switch_2_2026-08-21.asc:
 *   U3  MAXM86161   I2C 0x62, VLED from the 5V boost, LDO_EN strapped to 1V8
 *   U4  LSM6DSV16BX I2C 0x6b, INT1 -> P0.16
 *   U6  BQ25120A    I2C 0x6a, CD -> P1.00 (P1.09 before the 2026-09-23 board)
 *   U1  TPS61240    5V boost, BOOST_EN on P0.12
 *   U5  ANNA-B402   SCL P0.14, SDA P0.20
 *
 * Power model
 * -----------
 * The optical front end dominates draw: green LED1 at ~15 mA plus the 5V
 * boost. Running it continuously is pointless when the ring is on a desk
 * and wasteful even when worn. So:
 *
 *   IDLE       PPG off, boost off, IMU wake-on-motion armed. Sleeps here
 *              until the ring is picked up.
 *   MEASURING  PPG on for measure_window_ms, then back to IDLE until the
 *              next window. Duty cycle is window/period.
 *   CHARGING   Everything optical off. A charger delivering 20 mA should
 *              not be fighting the LEDs.
 *
 * The phone can override the duty cycle or force a window at any time via
 * the Ring Service control characteristic. See APP_INTEGRATION.md.
 *
 * The one deliberate hole in that model is the sleep wear check: while a
 * sleep session is open, IDLE opens a short PPG window anyway, because
 * stillness alone cannot tell a sleeping hand from a nightstand. See
 * "Sleep wear checks" below for the cost and the reasoning.
 *
 * The other is a workout the app has started (opcode 0x0B): the PPG then
 * stays on for the whole session, because heart rate is what prices
 * exercise the step counter cannot see. See WORKOUT_MAX_MS for the limits
 * that stop a forgotten workout draining the battery.
 */

#include "ble.h"
#include "calories.h"
#include "history.h"
#include "hr.h"
#include "hrv.h"
#include "imu.h"
#include "maxm86161.h"
#include "ota.h"
#include "profile.h"
#include "selftest.h"
#include "sleep.h"
#include "spo2.h"
#include "spot.h"
#include "steps.h"
#include "thermo.h"
#include "charge_guard.h"
#include "wdt.h"

#include <zephyr/device.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <stdlib.h>
#include <string.h>

#include <mpsl_temp.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/*
 * sleep.c's verdict goes straight out on the wire as ring_activity.wear_state,
 * so the two numberings have to agree. They are declared apart on purpose --
 * ble.h is the wire contract and must not depend on a sensing module -- which
 * is exactly the arrangement that drifts silently. Not here.
 */
BUILD_ASSERT((int)SLEEP_WEAR_UNKNOWN == RING_WEAR_UNKNOWN);
BUILD_ASSERT((int)SLEEP_WEAR_WORN == RING_WEAR_WORN);
BUILD_ASSERT((int)SLEEP_WEAR_NOT_WORN == RING_WEAR_NOT_WORN);

#define VLED_BOOST	DEVICE_DT_GET(DT_NODELABEL(vled_boost))
#define I2C_BUS		DEVICE_DT_GET(DT_NODELABEL(i2c0))

/* Which LED drives the exposure. LED1 green 530nm gives the best pulse SNR. */
#define PPG_LED		LEDC_LED1
/*
 * Green LED drive, 0.12 mA per LSB in the 31 mA range: 0xFF is ~30.6 mA,
 * 0x80 ~15.4 mA. See CONFIG_RING_PPG_LED_PA for the trade: the test builds
 * run 0xFF with 4x averaging (the 2026-10-08 sweep's pick), production a
 * quarter of that LED energy until an A/B against a WHOOP decides.
 */
#define PPG_LED_PA	CONFIG_RING_PPG_LED_PA

/*
 * Drive currents for the SpO2 pair. Starting points, not calibrated: the
 * ratio of ratios divides out absolute intensity, so these only have to
 * put both channels in a sensible part of the ADC range without
 * saturating. Equal currents are the conventional place to begin.
 */
#define SPO2_IR_PA	0x80
#define SPO2_RED_PA	0x80

/*
 * BENCH ONLY -- remove before anything ships.
 *
 * Holds the green LED (LED1) on solid as a power indicator, so "is the board
 * actually running?" is answerable by looking at it instead of by trying to
 * attach a debugger. Several hours went into faults that turned out to be an
 * unpowered board presenting as a dead SWD link.
 *
 * It keeps the 5 V boost enabled permanently, so it costs real current and
 * defeats the whole idle power model.
 *
 * Controlled from Kconfig (CONFIG_RING_BENCH_POWER_LED, under RING_BENCH).
 * It used to be a hand-edited 1/0 on this line, with a whole duplicate
 * main.c.bench kept alongside for the other setting -- which is exactly how
 * a bench instrument survives into a shipped image.
 */
#if defined(CONFIG_RING_BENCH_POWER_LED)
#define BENCH_POWER_LED		1
#else
#define BENCH_POWER_LED		0
#endif
/* ~5.8 mA in the 31 mA range: clearly visible, not hot. */
#define BENCH_LED_PA		0x30

/* Matches PPG_SR_100HZ programmed in the driver. */
#define SAMPLE_RATE_HZ		100
#define POLL_INTERVAL_MS	20

/* --- duty cycle defaults, overridable from the app --------------------- */

/*
 * How long the PPG runs each time it wakes. The v0.6.2 detector (hr.c)
 * needs 10 s of signal for its first spectrum and three agreeing estimates
 * after that, so ~12-13 s before any reading; 25 s leaves ~12 s of heart
 * rate per window. It was 15 s, sized for the old detector, which would
 * now yield at most a couple of seconds.
 */
#define MEASURE_WINDOW_MS	25000
/*
 * How often a measurement window starts while the ring is being worn.
 * 60 s by default; daily.conf stretches it. See CONFIG_RING_MEASURE_PERIOD_S.
 */
#define MEASURE_PERIOD_MS	((uint32_t)CONFIG_RING_MEASURE_PERIOD_S * 1000U)
/* Abandon a window early if no finger shows up. */
#define NO_FINGER_TIMEOUT_MS	6000
/* Charger state is cheap to poll and needs to be responsive. */
#define PMIC_POLL_MS		2000
/* Battery and GSR change slowly and cost I2C traffic. */
#define SLOW_SENSE_MS		30000
/* Deviation from 1 g that counts as movement. */
#define STILL_MG		120
/*
 * No movement for this long means it is off a finger: stop probing on a
 * timer and wait for the IMU interrupt instead.
 */
#define STILL_TIMEOUT_MS	180000

/* --- sleep wear checks -------------------------------------------------- */

/*
 * Sleep wear checks: why the power model has a hole in it.
 *
 * sleep.c decides "asleep" from stillness, and stillness cannot tell a
 * sleeping hand from a nightstand. A ring left beside the bed logs a full
 * night -- confirmed in simulation, not a hypothesis. The only wear signal
 * this board has is the PPG DC level (hr.c: ~2,860 with nothing on the
 * sensor against ~53,000 on skin, measured, one of the few things actually
 * proven here), and a ring that is off a finger stops finding one, stops
 * refreshing last_motion, and goes stale under STILL_TIMEOUT_MS about three
 * minutes later -- after which nothing opens a window and there is nothing
 * to read. The sensor switches itself off precisely when the answer would
 * have been interesting.
 *
 * Three ways out were on the table:
 *
 *   1. Sample the PPG anyway, a few seconds at a time, while a session is
 *      open. Costs LED current at night, which is what the whole idle model
 *      exists to avoid, but it is the only option that produces evidence
 *      rather than a guess.
 *   2. Require some minimum micro-movement per session -- a worn ring
 *      twitches, a table does not. Free, and an invented threshold: nothing
 *      here has ever been compared against a sleeping person, and the
 *      failure mode is rejecting the nights of whoever sleeps most still.
 *      This codebase does not ship uncalibrated heuristics as measurements
 *      (STATUS.md, R5/R5a), so no.
 *   3. Say nothing and let the app work it out. Cheapest and honest, but
 *      the app has no wear signal of its own either, so it amounts to
 *      relabelling the bug.
 *
 * Taken: 1 for the evidence, 3 for what is done with it. The ring spends
 * the LED current to take a real reading, and then reports the reading
 * instead of acting on it -- a session that fails the check is still
 * reported as sleep, with the verdict and the raw check counts alongside
 * it. Suppressing it in firmware would trade a false positive the app can
 * filter for a false negative nobody can see, and FINGER_DC_MIN was
 * measured with a finger pressed against a bench sensor, never with a ring
 * worn loosely on a sleeping hand.
 *
 * WHAT IT COSTS. Less than it looks, and the reason is worth reading,
 * because it also corrects something the documentation had wrong.
 *
 * STILL_TIMEOUT_MS is not a stillness timeout. last_motion is refreshed by
 * hr_finger_present() in every ordinary window (see RING_MEASURING), so a
 * ring that is WORN never goes stale however still the wearer is: it keeps
 * its 15 s-in-60 duty cycle right through the night. What actually goes
 * stale is a ring that is OFF a finger, which stops finding one, stops
 * refreshing last_motion, and falls silent about three minutes later.
 *
 * So the front end is already running during a worn night, and the sessions
 * that need corroborating are exactly the ones nothing is looking at. The
 * check is therefore paid for by the case it catches:
 *
 *   worn, 8 h    at most one extra 6 s window per session, and usually
 *                none -- the scheduled windows answer the question on
 *                their way out anyway. Simulated across 38 duty-cycle
 *                phases: LED time changed by -9 s to +0 s. (Negative
 *                because a 6 s wear window pushes next_window out like
 *                any other, so it sometimes displaces a 15 s scheduled
 *                one. That is lost heart rate, not a saving.)
 *
 *   nightstand,  16 windows x 6 s = ~96 s of LED1 per night, against the
 *   8 h          ~12 s the same night cost before. At PPG_LED_PA (0x80),
 *                ~15.4 mA off the 5 V rail, that is ~0.41 mAh at 5 V, or
 *                ~0.65 mAh referred to a 3.7 V cell at an ASSUMED 85 %
 *                boost efficiency, before the AFE's own draw.
 *
 * Against a battery NOBODY HAS EVER CHARACTERISED, so what fraction of a
 * night that is remains unknown -- on a 15 mAh cell, a few percent. The
 * arithmetic is arithmetic: the efficiency is assumed, the AFE current is
 * unknown, and the window counts come from scratchpad/sim_sleep_wear.c,
 * which models this policy rather than running this code. Measure it on the
 * first board that works and move
 * CONFIG_RING_SLEEP_WEAR_CHECK_INTERVAL_MIN against a real number.
 *
 * The number that should worry you is not this one. A worn night already
 * costs ~5,745 s of LED -- roughly 39 mAh at the cell under the same
 * assumptions -- because of the duty cycle described above. That is
 * pre-existing, it is sixty times this, and it is STATUS.md R13.
 */
#if defined(CONFIG_RING_SLEEP_WEAR_CHECK)
#define WEAR_CHECK_ENABLED	1
#define WEAR_CHECK_INTERVAL_MS	\
	((uint32_t)CONFIG_RING_SLEEP_WEAR_CHECK_INTERVAL_MIN * 60000U)
#define WEAR_CHECK_WINDOW_MS	\
	((uint32_t)CONFIG_RING_SLEEP_WEAR_CHECK_WINDOW_MS)
#else
/*
 * Deliberately 0/0 rather than #ifdef'd out of the code below. Everything
 * that uses these folds away at WEAR_CHECK_ENABLED == 0 but still gets
 * compiled, so the disabled configuration cannot rot -- which is what
 * happened to main.c.bench when a build variant stopped being compiled.
 */
#define WEAR_CHECK_ENABLED	0
#define WEAR_CHECK_INTERVAL_MS	0U
#define WEAR_CHECK_WINDOW_MS	0U
#endif

/*
 * Heart-rate test builds: one window, opened at boot, never closed. Same
 * 1/0 shape as WEAR_CHECK_ENABLED so the off path is still compiled. See
 * CONFIG_RING_HR_CONTINUOUS.
 */
#if defined(CONFIG_RING_HR_CONTINUOUS)
#define HR_CONTINUOUS		1
#else
#define HR_CONTINUOUS		0
#endif

/* Demo builds: no window opens unless the app asks. See
 * CONFIG_RING_PPG_ON_DEMAND.
 */
#if defined(CONFIG_RING_PPG_ON_DEMAND)
#define PPG_ON_DEMAND		1
#else
#define PPG_ON_DEMAND		0
#endif

/*
 * Red held on while charging; see CONFIG_RING_CHARGE_LED. ~15.4 mA peak in
 * the 31 mA range, ~2 mA average at led_solid()'s ~12.7 % duty. Higher than
 * BENCH_LED_PA because the eye is roughly a tenth as sensitive at 660 nm as
 * at 530 nm, so the green figure would read as barely lit in red.
 */
#if defined(CONFIG_RING_CHARGE_LED)
#define CHARGE_LED		1
#else
#define CHARGE_LED		0
#endif
#define CHARGE_LED_PA		0x80

/*
 * Shortest window whose DC reading is worth recording. Matches the ~4 s
 * settling figure MEASURE_WINDOW_MS is sized around; a window cut shorter
 * than this -- by a failing sensor, or by an app that set a very short duty
 * cycle -- is recorded as "could not check", never as "not worn".
 */
#define WEAR_SETTLE_MS		4000

/* --- pedometer sampling ------------------------------------------------ */

/*
 * How fast the IMU is polled while the ring might be walking.
 *
 * Not a tuning preference. Walking is 1.5-2.5 Hz and a footfall is a
 * narrow peak, so the idle 200 ms poll sits barely above Nyquist and the
 * detector loses steps outright rather than merely adding noise -- in
 * simulation it counted essentially nothing at 200 ms below a 250 mg
 * magnitude swing, against 0-1 % error at 40 ms. See the table in steps.h.
 *
 * The cost is bounded: an extra ~20 accelerometer reads a second, each one
 * a 6-byte I2C burst, and only while the wearer is actually moving. Set
 * against the optical front end's ~15 mA for 15 s in every 60 while worn,
 * it is noise. While the ring is still -- which is the whole of the night,
 * and the case the idle power model was built for -- polling stays at
 * IDLE_POLL_MS, and there are no steps to miss.
 */
#define STEP_POLL_MS		40
#define IDLE_POLL_MS		200

/*
 * Deviation from 1 g that switches to the fast poll. Deliberately well
 * below STILL_MG: that threshold decides wear and measurement windows,
 * where a false positive lights the LEDs, but this one only costs a
 * faster poll, and it has to trip on gentle walking that never deviates
 * 120 mg in the first place -- exactly the motion the 200 ms poll cannot
 * see.
 */
#define STEP_MOTION_MG		50

/*
 * How long the fast poll is held after the last qualifying motion. Covers
 * the pause at a kerb or between strides without flapping between rates.
 */
#define STEP_POLL_HOLD_MS	10000

/* --- GSR stream -------------------------------------------------------- */

/*
 * Sample interval for the raw GSR stream. Skin conductance responses peak
 * roughly 1.4 s after onset, so 10 Hz is the floor at which the rise is
 * resolvable at all; 20 Hz is used so ordinary loop jitter cannot drop the
 * effective rate below that floor. The stream is opt-in and off by
 * default, which is what pays for the extra conversions -- and for
 * GSR_PWR being held on the whole time, which suspends the analog front
 * end's duty cycling entirely.
 */
#define GSR_STREAM_INTERVAL_MS	50

/* Loop cadence needed to hit that interval, whatever state the ring is in. */
#define GSR_STREAM_POLL_MS	20

/*
 * How long to wait before trying again after a failed start. The likely
 * causes are permanent -- an ADC that is not ready, a channel that will not
 * configure -- but each attempt costs an 800 ms settle, so retrying slowly
 * is the difference between recovering from something transient and
 * spending a third of the time asleep in a settle that never works.
 */
#define GSR_START_RETRY_MS	30000

enum ring_state {
	RING_IDLE,
	RING_MEASURING,
	RING_CHARGING,
};

static const char *const state_name[] = {
	[RING_IDLE] = "idle",
	[RING_MEASURING] = "measuring",
	[RING_CHARGING] = "charging",
};

static struct maxm86161 ppg;
static struct hr hr_state;
static uint32_t samples[FIFO_DEPTH];

/* Cleared when the PPG stops answering, so ppg_on() knows to re-probe. */
static bool ppg_present;

/*
 * Which LEDs the current measurement window is running.
 *
 * Latched when the window opens rather than read live, so a mode change
 * part-way through cannot leave report() demultiplexing the FIFO by the
 * wrong rule. The new mode takes effect at the next window.
 */
static bool spo2_window;

/*
 * Consecutive failed FIFO reads.
 *
 * A part that wedged after a successful boot probe used to log an error
 * forever: ppg_present stayed true, so ppg_on() never re-probed and
 * RING_FLAG_PPG_OK never cleared, and the app was told the sensor was
 * healthy. Only a reset recovered it -- and a part wedging mid-run is the
 * failure this board actually shows, see POSTMORTEM.md.
 *
 * Five in a row at the 20 ms poll interval is a tenth of a second: short
 * enough to recover quickly, long enough not to fire on one bad read.
 */
static uint8_t ppg_fail_count;
#define PPG_FAIL_LIMIT		5

/*
 * Whether imu_init() actually configured the device -- NOT whether the bus
 * works.
 *
 * imu_init() can fail after WHO_AM_I has already succeeded: the CTRL1 write
 * is the last thing it does, and if that write fails the part is left in its
 * power-down default at ODR 0. It then answers reads perfectly well and
 * returns zeros, so "a read succeeded" is not evidence the accelerometer is
 * running. Without this, the idle path set RING_FLAG_IMU_OK for a device
 * that was never started and whose wake interrupt was never armed.
 */
static bool imu_ready;

/*
 * Consecutive failed imu_magnitude_mg() reads while idle.
 *
 * imu_ready used to be cleared only by a failed init, never by a part that
 * had been working and then stopped answering, so an IMU that died mid-
 * session stayed dead until reset -- no wake-on-motion for the rest of the
 * run. This is the PPG's ppg_fail_count pattern applied to the IMU: at the
 * limit, drop imu_ready and let the existing retry path re-init the part.
 *
 * RING_IDLE sleeps 200 ms per pass, so ten in a row is about two seconds:
 * long enough that a single bus transient does not tear down a healthy
 * device, short enough that a real death is picked up almost immediately.
 */
static uint8_t imu_fail_count;
#define IMU_FAIL_LIMIT		10

/*
 * Consecutive re-inits that bought nothing.
 *
 * imu_fail_count used to pull next_imu_retry forward to `now`, which threw
 * the 60 s backoff away: a part whose imu_init() succeeds but whose reads
 * always fail cycled init -> ten failed reads -> init, about two seconds per
 * lap, for ever. On a marginal bus that is roughly six and a half seconds of
 * I2C traffic every ten seconds, spent re-discovering the same answer.
 *
 * The backoff is now honoured, and this counts the laps: every time
 * IMU_FAIL_LIMIT trips, including the first, which follows the boot
 * imu_init() rather than a re-init. Three init-then-fail cycles in a row
 * with no good read in between is not a transient; it is the split failure
 * where the part answers WHO_AM_I and configures cleanly but never produces
 * a sample. Stop, say so once, and leave it until a reset. Any successful
 * read clears the count, so a part that really does recover is never
 * written off.
 */
static uint8_t imu_reinit_count;
#define IMU_REINIT_LIMIT	3

/* Set when IMU_REINIT_LIMIT trips; only a reset clears it. */
static bool imu_unrecoverable;

/*
 * Consecutive failures of the pedometer's own accelerometer read inside a
 * measurement window. Separate from imu_fail_count, which belongs to the
 * IMU health machinery in RING_IDLE and decides whether the part is dead;
 * this one only decides whether to keep asking during this window. Three
 * is enough to distinguish a wedged part from one bad transaction, and
 * cheap to be wrong about -- the cost is some steps missed in one window.
 */
static uint8_t act_fail_count;
#define ACT_FAIL_LIMIT		3

/* How often to retry a failed imu_init(). It is idempotent and cheap. */
#define IMU_RETRY_MS		60000

/* Deviation from 1 g that arms the wake interrupt. */
#define WAKE_THRESHOLD_MG	80

/*
 * Consecutive failed PMIC polls.
 *
 * A PMIC error must not move the state machine -- that was the charger bug.
 * But the only exit from RING_CHARGING is a successful poll reporting "not
 * charging", so a PMIC that never answers again would park the ring there
 * forever and it would never measure again. After this many failures in a
 * row the charger can no longer be confirmed, so idle is the better guess.
 *
 * 15 x PMIC_POLL_MS = 30 s: far beyond any transient, and the cost of being
 * wrong is running the LEDs against a 20 mA charger, not a hazard.
 */
static uint8_t pmic_fail_count;
#define PMIC_FAIL_LIMIT		15

static enum ring_state state = RING_IDLE;
static uint32_t measure_window_ms = MEASURE_WINDOW_MS;
static uint32_t measure_period_ms = MEASURE_PERIOD_MS;
static atomic_t force_measure;

/* Set by control opcode 0x0C; acted on by the main loop. */
static atomic_t ship_request;

/*
 * Opcodes 0x10 (PPG tune) and 0x11 (TX power), handed to the main loop like
 * everything else that touches I2C or waits on an HCI reply. One atomic
 * each, with REQ_PENDING marking a request so that 0 means "none":
 *   ppg_tune_request  REQ_PENDING | pa | led_rge << 8 | adc_rge << 12 |
 *                     avg_log2 << 16
 *   tx_power_request  REQ_PENDING | (uint8_t)dbm
 */
#define REQ_PENDING		BIT(24)
static atomic_t ppg_tune_request;
static atomic_t tx_power_request;

/* Green LED drive for heart-rate windows. Opcode 0x10 changes it; RAM only. */
static uint8_t ppg_led_pa = PPG_LED_PA;
/* Ship mode written: stop polling the PMIC, which would park CD low. */
static bool shipping;

/*
 * steps.c/sleep.c/calories.c have no locking of their own -- unlike
 * latest_status/latest_activity in ble.c, their state is more than one
 * scalar and is read-modify-written every pass through RING_IDLE and
 * RING_MEASURING. Calling their reset/setter functions straight from a
 * BLE control callback, which runs on the BT RX thread, would race the
 * main loop's steps_update()/sleep_feed()/calories_update_minute() --
 * concretely, sleep_feed() reads steps_count() and diffs it against a
 * snapshot, so a steps_reset() landing in between the two makes that
 * diff go deeply negative and wrap to a huge uint32_t, which
 * evaluate_minute() would read as an enormous step count and
 * misclassify the minute. Same atomic-handoff pattern as force_measure
 * above: the callback only sets a flag/value, and only the main loop
 * ever calls into steps.c/sleep.c/calories.c.
 */
static atomic_t activity_reset_pending;
static atomic_t pending_weight_kg_x10;

/*
 * Age and sex from opcode 0x0A, packed as BODY_PENDING | age << 8 | sex so
 * that one atomic carries both and 0 still means "nothing pending".
 */
#define BODY_PENDING		(1 << 16)
static atomic_t pending_body;

/* Workout start/stop from opcode 0x0B: -1 nothing pending, else the type. */
static atomic_t workout_request = ATOMIC_INIT(-1);

/* --- workouts ---------------------------------------------------------- */

/*
 * A workout holds the PPG on for its whole length, because heart rate is
 * the only thing that prices rowing or cycling and a 15 s sample in every
 * 60 is too thin to average. That is the most expensive thing this ring
 * can do, so two limits keep a forgotten workout from draining it:
 *
 * WORKOUT_MAX_MS ends any workout after four hours. Long enough for any
 * session a ring wearer is plausibly doing, short enough that a phone
 * that never sends the stop costs one bad afternoon rather than the
 * battery.
 *
 * WORKOUT_NO_FINGER_MS closes a workout window that has seen no finger
 * for two minutes -- a ring taken off mid-session. The workout itself
 * carries on: the next window opens one measurement period later and
 * gives up after NO_FINGER_TIMEOUT_MS if it still finds nothing, so an
 * empty ring costs 6 s of LED a minute instead of 60.
 */
#define WORKOUT_MAX_MS		(4LL * 60 * 60 * 1000)
#define WORKOUT_NO_FINGER_MS	120000

/*
 * A minute's heart rate is its mean over the seconds that had one, and it
 * only counts if at least this many did. Fewer, and the minute is priced
 * as having no heart rate (see calories.h) -- half a minute of readings
 * is an average; five seconds of them is an anecdote.
 */
#define WORKOUT_HR_MIN_SECONDS	30

static int64_t workout_started_ms;
static uint8_t workout_end_reason;	/* WORKOUT_END_*, for the packet */

/* Heart rate collected by report() once a second, drained every minute. */
static uint32_t minute_hr_sum_x10;
static uint16_t minute_hr_count;

/* --- on-ring history --------------------------------------------------- */

/*
 * One record goes to flash every epoch whether or not a phone is
 * connected -- see history.h. Heart rate is the mean of report()'s
 * once-a-second readings over the epoch, collected beside the workout
 * minute's; the flags are ORed in on every pass by history_epoch().
 */
#define HISTORY_EPOCH_MS	((int64_t)CONFIG_RING_HISTORY_EPOCH_S * 1000)

static uint32_t epoch_hr_sum_x10;
static uint16_t epoch_hr_count;
static uint8_t epoch_flags;
/* The rest of a v2 record, gathered the same way. 0 = none for HR. */
static uint8_t epoch_hr_min;
static uint8_t epoch_hr_max;
static int32_t epoch_temp_sum;
static uint16_t epoch_temp_count;
static int32_t epoch_skin_sum;
static uint16_t epoch_skin_count;
static uint32_t epoch_imu_ms;		/* time covered by accelerometer reads */
static uint32_t epoch_motion_ms;	/* of which moving */
static uint8_t epoch_hot_flashes;
static struct spot_result epoch_spot;	/* last valid night/day reading */
static uint8_t spot_manual_reason;	/* SPOT_REASON_* of the last 0x14 */
static bool epoch_spot_breathing;	/* epoch_spot is a breathing exercise */

/* --- temperature, hot flashes, spot readings ------------------------------ */

/*
 * The nRF die temperature, every THERMO_SAMPLE_MS in every state but ship
 * mode, feeds thermo.c and the history; see thermo.h. ~50 us a read.
 *
 * mpsl_temperature_get() is called from the main thread. Its header asks
 * for MPSL's low-priority context, but Nordic's own sensor driver for the
 * same peripheral (nrf/drivers/mpsl/temp_nrf5) calls it from whichever
 * thread fetches the sample, which is what this does without pulling in
 * the sensor subsystem.
 */
#define THERMO_SAMPLE_MS	10000

/*
 * The PPG sensor face's own temperature, once per window this far in: by
 * then the part has been powered for a while and is against the skin if
 * it is going to be. Only kept when the window sees a finger -- otherwise
 * it is the temperature of the air in front of the sensor.
 */
#define SKIN_TEMP_AT_MS		15000
/* Passes (20 ms each) to wait for that conversion before giving up. */
#define SKIN_TEMP_MAX_POLLS	10

static int16_t skin_c100 = THERMO_NONE;

/*
 * The last wear verdict a window produced, judged the way sleep_note_wear()
 * judges it, at the close of a settled window. Thermo and spot readings
 * act on it. Cleared on the charger: whatever comes off it has to be
 * found on a finger again.
 */
static bool worn_verdict;

/*
 * The open spot reading's own RMSSD (see hrv_session). Which reading is
 * open, if any, is spot_active().
 */
static struct hrv_session spot_hrv;
static struct spot_result last_spot;
static uint32_t last_spot_uptime_s;

/* Opcode 0x12 and 0x13 settings, handed over from the BT RX thread. */
#define SPOT_REQ_PENDING	BIT(30)
static atomic_t spot_cfg_request;
static atomic_t hot_flash_request;
static atomic_t spot_now_request;

/*
 * Requested GSR stream state, handed over from the BLE callback.
 *
 * gsr_stream_start() sleeps 800 ms for the analog front end to settle and
 * touches the ADC and a GPIO; the control callback runs on the BT RX
 * thread, where doing any of that would be wrong. -1 means nothing
 * pending, 0 and 1 are the requested state.
 */
static atomic_t gsr_stream_request = ATOMIC_INIT(-1);
static bool gsr_stream_active;

static uint16_t last_hr_x10;
static uint16_t battery_mv;
static int16_t gsr_mv = -1;
static uint8_t subsystem_flags;

/* --- BLE control ------------------------------------------------------- */

static void cb_measure_now(void)
{
	atomic_set(&force_measure, 1);
}

static void cb_set_duty(uint16_t window_s, uint16_t period_s)
{
	/*
	 * 0/0 hands the duty cycle back to the build's own. It used to clamp
	 * to 5 s every 5 s -- the LED on nearly all day -- which is exactly
	 * what an app reaching for "back to normal" would not want.
	 */
	if (window_s == 0U && period_s == 0U) {
		measure_window_ms = MEASURE_WINDOW_MS;
		measure_period_ms = MEASURE_PERIOD_MS;
		LOG_INF("duty restored: %u s window every %u s",
			MEASURE_WINDOW_MS / 1000U, MEASURE_PERIOD_MS / 1000U);
		return;
	}

	/* Clamp to something the hardware and the battery can survive. */
	if (window_s < 5) {
		window_s = 5;
	}
	if (window_s > 300) {
		window_s = 300;
	}
	if (period_s < window_s) {
		period_s = window_s;
	}
	if (period_s > 3600) {
		period_s = 3600;
	}

	measure_window_ms = (uint32_t)window_s * 1000U;
	measure_period_ms = (uint32_t)period_s * 1000U;

	LOG_INF("duty set: %u s window every %u s (%u%%)", window_s, period_s,
		(100U * window_s) / period_s);
}

static void cb_stream_ppg(bool on)
{
	if (on) {
		atomic_set(&force_measure, 1);
	}
}

static void cb_set_weight(uint16_t weight_kg_x10)
{
	/*
	 * 0 is the "nothing pending" sentinel the main loop looks for, so a
	 * literal 0 from the app is nudged to 1 -- calories_set_weight()
	 * clamps anything below 20.0 kg up to the same 20.0 kg floor anyway,
	 * so this changes nothing about the value that is actually applied.
	 */
	atomic_set(&pending_weight_kg_x10, weight_kg_x10 ? weight_kg_x10 : 1);
}

static void cb_reset_activity(void)
{
	atomic_set(&activity_reset_pending, 1);
}

static void cb_set_body(uint8_t age_years, uint8_t sex)
{
	atomic_set(&pending_body,
		   BODY_PENDING | ((atomic_val_t)age_years << 8) | sex);
}

static void cb_workout(uint8_t type)
{
	atomic_set(&workout_request, type);
	if (type != WORKOUT_NONE) {
		/* Look for a heart rate now, not at the next scheduled window. */
		atomic_set(&force_measure, 1);
	}
}

static void cb_ship_mode(void)
{
	atomic_set(&ship_request, 1);
}

static void cb_ppg_tune(uint8_t led_pa, uint8_t led_rge, uint8_t adc_rge,
			uint8_t avg_log2)
{
	atomic_set(&ppg_tune_request,
		   REQ_PENDING | led_pa | ((atomic_val_t)led_rge << 8) |
		   ((atomic_val_t)adc_rge << 12) |
		   ((atomic_val_t)avg_log2 << 16));
}

static void cb_tx_power(int8_t dbm)
{
	atomic_set(&tx_power_request, REQ_PENDING | (uint8_t)dbm);
}

/* All three are at most 720, ten bits each. */
static void cb_spot_config(uint16_t night_min, uint16_t day_min,
			   uint16_t window_s)
{
	atomic_set(&spot_cfg_request,
		   SPOT_REQ_PENDING | (night_min & 0x3FF) |
		   ((atomic_val_t)(day_min & 0x3FF) << 10) |
		   ((atomic_val_t)(window_s & 0x3FF) << 20));
}

static void cb_hot_flash_config(uint8_t mode, uint8_t rise_c10)
{
	atomic_set(&hot_flash_request,
		   REQ_PENDING | mode | ((atomic_val_t)rise_c10 << 8));
}

/* 0 = none pending, else 1 + the SPOT_REASON_* that came with it. */
static void cb_spot_now(uint8_t reason)
{
	atomic_set(&spot_now_request, 1 + (atomic_val_t)reason);
}

static void cb_stream_gsr(bool on)
{
	atomic_set(&gsr_stream_request, on ? 1 : 0);
}

static void cb_spo2_mode(bool on)
{
	/*
	 * The mode itself is read at the top of each window, so this only
	 * asks for a window to happen soon. A window already running in the
	 * other mode finishes first -- switching the LEDs underneath a
	 * half-collected measurement would corrupt both.
	 */
	ARG_UNUSED(on);
	atomic_set(&force_measure, 1);
}

static const struct ble_control_cbs control_cbs = {
	.stream_ppg = cb_stream_ppg,
	.stream_imu = NULL,
	.measure_now = cb_measure_now,
	.set_duty = cb_set_duty,
	.set_weight = cb_set_weight,
	.reset_activity = cb_reset_activity,
	.stream_gsr = cb_stream_gsr,
	.spo2_mode = cb_spo2_mode,
	.set_body = cb_set_body,
	.workout = cb_workout,
	.ship_mode = cb_ship_mode,
	.ppg_tune = cb_ppg_tune,
	.tx_power = cb_tx_power,
	.spot_config = cb_spot_config,
	.hot_flash_config = cb_hot_flash_config,
	.spot_now = cb_spot_now,
};

/* --- status ------------------------------------------------------------ */

static void publish_status(void)
{
	struct ring_status s = {
		.state = (uint8_t)state,
		.flags = subsystem_flags,
		.hr_x10 = last_hr_x10,
		.battery_mv = battery_mv,
		.gsr_mv = gsr_mv,
		.ppg_dc = (uint32_t)hr_baseline(&hr_state),
		.ppg_ac = (uint16_t)hr_amplitude(&hr_state),
		.uptime_s = (uint32_t)(k_uptime_get() / 1000),
	};

	if (state == RING_CHARGING) {
		s.flags |= RING_FLAG_CHARGER;
	}
	/*
	 * In SpO2 mode the green LED is dark, so hr_finger_present() -- which
	 * watches the green DC level -- would report no finger throughout a
	 * perfectly good measurement. The flag means "something is on the
	 * sensor", which the red/IR DC answers just as well.
	 */
	if (spo2_window ? spo2_finger_present() : hr_finger_present(&hr_state)) {
		s.flags |= RING_FLAG_FINGER;
	}
	if (s.ppg_dc > 0) {
		s.perfusion_x10 = (uint16_t)((s.ppg_ac * 1000U) / s.ppg_dc);
	}

	ble_publish_status(&s);
}

/*
 * Start, stop and feed the raw GSR stream. Called from the main loop in
 * every state, because skin conductance has nothing to do with whether the
 * optical front end happens to be running.
 *
 * BLOCKING: the start path sleeps 800 ms for the front end to settle. That
 * is charged to the watchdog budget by the caller, which feeds immediately
 * afterwards.
 */
static void service_gsr_stream(int64_t now, int64_t *next_sample)
{
	static int16_t batch[GSR_MAX_SAMPLES_DEFAULT_MTU];
	static uint8_t batch_n;
	atomic_val_t request = atomic_set(&gsr_stream_request, -1);

	if (request == 1 && !gsr_stream_active) {
		if (gsr_stream_start() == 0) {
			gsr_stream_active = true;
			batch_n = 0;
			*next_sample = now;
		} else {
			/*
			 * Retry rather than going silently dead. Without this
			 * the request has already been consumed and
			 * gsr_stream_active is still false, so neither branch
			 * can fire again while the app still believes the
			 * stream is on -- it would stay dead until the user
			 * toggled it off and back on.
			 */
			LOG_ERR("GSR stream could not start, retrying in %u s",
				GSR_START_RETRY_MS / 1000U);
			*next_sample = now + GSR_START_RETRY_MS;
		}
	} else if (request == -1 && !gsr_stream_active &&
		   ble_gsr_stream_requested() && now >= *next_sample) {
		/* The retry itself. */
		if (gsr_stream_start() == 0) {
			gsr_stream_active = true;
			*next_sample = now;
		} else {
			*next_sample = now + GSR_START_RETRY_MS;
		}
	} else if (request == 0 && gsr_stream_active) {
		gsr_stream_stop();
		gsr_stream_active = false;
		batch_n = 0;
	}

	/*
	 * A phone that walks away without turning the stream off would
	 * otherwise leave the analog front end powered until the battery
	 * died; the stream flag is cleared on disconnect.
	 *
	 * Deliberately NOT ble_gsr_streaming(), which also requires the CCC
	 * subscription: an app that sends the opcode before subscribing
	 * would have the front end powered up and then torn straight back
	 * down on the very next pass.
	 */
	if (gsr_stream_active && !ble_gsr_stream_requested()) {
		gsr_stream_stop();
		gsr_stream_active = false;
		batch_n = 0;
		return;
	}

	if (!gsr_stream_active || now < *next_sample) {
		return;
	}

	*next_sample = now + GSR_STREAM_INTERVAL_MS;

	int16_t raw = 0;

	if (gsr_stream_raw(&raw) != 0) {
		return;
	}

	batch[batch_n++] = raw;

	/*
	 * Publish a full batch only. At the default MTU that is seven
	 * samples, so a notification every 350 ms -- comfortably inside one
	 * unfragmented packet, which is the whole reason the batch is sized
	 * against the default rather than the negotiated MTU.
	 */
	if (batch_n >= ARRAY_SIZE(batch)) {
		ble_publish_gsr(batch, batch_n);
		batch_n = 0;
	}
}

/*
 * Say what the activity counters are doing, over RTT.
 *
 * Not a diagnostic that can be compiled out: until a phone has
 * successfully subscribed to the Ring Service -- which per STATUS.md R10
 * has never happened -- this log line is the ONLY way to find out whether
 * the pedometer counts anything on a real wrist, finger or bench shake.
 * Bringing these features up without it means walking a hundred steps and
 * then guessing.
 *
 * Only speaks when something changed. A still ring overnight has nothing
 * to report and would otherwise push the boot messages out of an 8 kB RTT
 * buffer with identical lines; a sleep transition is exactly the event
 * worth seeing, so it is never suppressed.
 */
static void log_activity(void)
{
	static uint32_t last_steps;
	static bool last_asleep;
	static bool primed;

	uint32_t steps = steps_count();
	bool asleep = sleep_is_asleep();

	if (primed && steps == last_steps && asleep == last_asleep) {
		return;
	}

	primed = true;
	last_steps = steps;
	last_asleep = asleep;

	uint32_t kcal_x1000 = calories_total_x1000();

	LOG_INF("activity: %u steps, %u spm, %u.%03u kcal, %s (%u min, "
		"%u restless, %u total)", steps, steps_cadence_spm(),
		kcal_x1000 / 1000U, kcal_x1000 % 1000U,
		asleep ? "asleep" : "awake", sleep_session_minutes(),
		sleep_restless_minutes(), sleep_total_minutes());
}

static void publish_activity(void)
{
	struct ring_activity a = {
		.steps = steps_count(),
		.cadence_spm = steps_cadence_spm(),
		.kcal_x1000 = calories_total_x1000(),
		.sleep_state = sleep_is_asleep() ? SLEEP_STATE_ASLEEP
						 : SLEEP_STATE_AWAKE,
		.sleep_session_min = sleep_session_minutes(),
		.sleep_total_min = sleep_total_minutes(),
		.restless_min = sleep_restless_minutes(),
		.wear_state = (uint8_t)sleep_wear_state(),
		.wear_checks = sleep_wear_checks(),
		.wear_confirmed = sleep_wear_confirmed(),
	};

	ble_publish_activity(&a);
}

static void publish_hrv(void)
{
	struct ring_hrv h = {
		.rmssd_x10 = hrv_rmssd_x10(),
		.rmssd_beats = hrv_diffs(),
	};

	ble_publish_hrv(&h);
}

static void publish_spo2(void)
{
	struct spo2_result r;
	struct ring_spo2 out;

	spo2_result(&r);

	out.ratio_x1000 = r.ratio_x1000;
	out.percent = r.percent;
	out.flags = r.flags;

	ble_publish_spo2(&out);
}

static void publish_workout(void)
{
	struct calories_workout w;

	calories_workout_get(&w);

	struct ring_workout out = {
		.active = w.active,
		.type = w.type,
		.minutes = w.minutes,
		.hr_minutes = w.hr_minutes,
		.rest_minutes = w.rest_minutes,
		.fallback_minutes = w.fallback_minutes,
		.avg_hr_x10 = w.avg_hr_x10,
		.kcal_x1000 = w.kcal_x1000,
		.end_reason = w.active ? WORKOUT_END_NONE : workout_end_reason,
	};

	ble_publish_workout(&out);
}

static void publish_wellness(void)
{
	struct ring_wellness w = {
		.temp_c100 = thermo_temp_c100(),
		.baseline_c100 = thermo_baseline_c100(),
		.skin_c100 = skin_c100,
		.hot_flashes = thermo_hot_flash_count(),
		.spot_kind = last_spot.kind,
		.spot_hr_bpm = last_spot.hr_bpm,
		.spot_rmssd_ms = last_spot.rmssd_ms,
		.spot_beats = last_spot.beats,
		.spot_uptime_s = last_spot_uptime_s,
	};

	if (thermo_ready()) {
		w.flags |= WELLNESS_FLAG_THERMO_READY;
	}
	if (thermo_in_hot_flash()) {
		w.flags |= WELLNESS_FLAG_HOT_FLASH;
	}
	if (spot_active() != SPOT_NONE) {
		w.flags |= WELLNESS_FLAG_SPOT_RUNNING;
	}
	if (last_spot.valid) {
		w.flags |= WELLNESS_FLAG_SPOT_VALID;
	}

	ble_publish_wellness(&w);
}

/* Every call site that used to publish_status() alone now also publishes
 * activity, so the two characteristics never drift out of sync on the app
 * side -- a status update with stale steps/sleep data would be confusing
 * in exactly the way the health flags in publish_status() are not.
 */
static void publish_all(void)
{
	publish_status();
	publish_activity();
	publish_hrv();
	publish_spo2();
	publish_workout();
}

/*
 * One SpO2 frame: the IR sample from slot 1 and the red sample from slot 2.
 *
 * The part emits them consecutively, so red is paired with the IR that
 * came immediately before it. `have_ir` guards the case where the IR half
 * was lost to a FIFO overflow -- pairing red against a stale IR from an
 * earlier frame would bias the ratio rather than merely add noise.
 */
/* Consecutive IR samples with no red before the red channel is declared dead. */
#define LONELY_IR_LIMIT		50

static void report_spo2(uint8_t tag, uint32_t value)
{
	static uint32_t pending_ir;
	static bool have_ir;
	static uint32_t frames;
	static uint16_t lonely_ir;

	if (tag == TAG_PPG1_LEDC1) {
		/*
		 * Two IR samples in a row means slot 2 produced nothing. The
		 * most likely cause is a sample-rate code that does not match
		 * the number of populated slots, which the part accepts
		 * without complaint -- so say so rather than sit here pairing
		 * nothing for the whole window.
		 */
		if (have_ir && ++lonely_ir == LONELY_IR_LIMIT) {
			LOG_ERR("SpO2: %d IR samples with no red -- slot 2 is "
				"not firing, check PPG_CONFIG_2 against the "
				"slot count", LONELY_IR_LIMIT);
		}

		pending_ir = value;
		have_ir = true;
		return;
	}

	if (tag != TAG_PPG1_LEDC2) {
		LOG_WRN("unexpected FIFO tag 0x%02x in SpO2 mode (data %u)",
			tag, value);
		return;
	}

	if (!have_ir) {
		return;
	}

	have_ir = false;
	lonely_ir = 0;
	spo2_feed(value, pending_ir);

	if (++frames < SAMPLE_RATE_HZ) {
		return;
	}
	frames = 0;

	struct spo2_result r;

	spo2_result(&r);

	if (r.flags & SPO2_FLAG_VALID) {
		LOG_INF("SpO2 R %u.%03u -> %u%% (UNCALIBRATED)",
			r.ratio_x1000 / 1000U, r.ratio_x1000 % 1000U,
			r.percent);
	} else {
		LOG_INF("SpO2 acquiring (%s)",
			spo2_finger_present() ? "finger on, no pulse yet"
					      : "no finger");
	}

	publish_all();
}

/*
 * Beat-to-beat intervals since the last Heart Rate Measurement, for its
 * RR-Interval field. Only the ones hr.c trusts -- the same ones HRV gets
 * -- so an app drawing them (a breathing exercise) sees the rhythm, not
 * the detector's misses. Oldest dropped first if a second ever holds more
 * than fit; discarded when a second ends with no rate to send them with,
 * and when a window opens, so none is carried across a gap.
 */
static uint16_t hrm_rr_ms[BLE_HRM_RR_MAX];
static uint8_t hrm_rr_n;

static void report(uint32_t raw)
{
	static uint32_t win_count;

	uint8_t tag = FIFO_TAG(raw);
	uint32_t value = FIFO_DATA(raw);
	uint16_t bpm_x10 = 0;

	if (spo2_window) {
		report_spo2(tag, value);
		return;
	}

	if (tag != TAG_PPG1_LEDC1) {
		LOG_WRN("unexpected FIFO tag 0x%02x (data %u)", tag, value);
		return;
	}

	bool beat = hr_update(&hr_state, value, &bpm_x10);

	/*
	 * Feed HRV only the intervals the detector vouches for. hr.c decides
	 * both parts of that: trusted means the interval passed the bpm range
	 * and agreed with the median, successive means the one before it did
	 * too and was genuinely adjacent. An untrusted interval is still
	 * offered, with successive false, so that it breaks the run rather
	 * than silently letting the next difference span the gap it left.
	 */
	if (beat && hr_last_ibi_trusted(&hr_state)) {
		if (hrm_rr_n == BLE_HRM_RR_MAX) {
			memmove(&hrm_rr_ms[0], &hrm_rr_ms[1],
				sizeof(hrm_rr_ms) - sizeof(hrm_rr_ms[0]));
			hrm_rr_n--;
		}
		hrm_rr_ms[hrm_rr_n++] = hr_last_ibi_ms(&hr_state);

		hrv_add_interval(hr_last_ibi_ms(&hr_state),
				 hr_last_ibi_successive(&hr_state));
		if (spot_active() != SPOT_NONE) {
			hrv_session_add(&spot_hrv, hr_last_ibi_ms(&hr_state),
					hr_last_ibi_successive(&hr_state));
		}
	}

	win_count++;

	if (beat && bpm_x10 > 0) {
		LOG_INF("beat   %u.%u bpm", bpm_x10 / 10U, bpm_x10 % 10U);
	}

	if (win_count >= SAMPLE_RATE_HZ) {
		int32_t amp = hr_amplitude(&hr_state);
		int32_t dc = hr_baseline(&hr_state);
		int pi = dc > 0 ? (int)((amp * 1000) / dc) : 0;

		if (bpm_x10 > 0) {
			last_hr_x10 = bpm_x10;
			/* One reading a second, for the workout minute. */
			if (minute_hr_count < UINT16_MAX) {
				minute_hr_sum_x10 += bpm_x10;
				minute_hr_count++;
			}
			/* And for the history epoch. */
			if (epoch_hr_count < UINT16_MAX) {
				epoch_hr_sum_x10 += bpm_x10;
				epoch_hr_count++;
			}
			{
				uint8_t bpm = (uint8_t)MIN((bpm_x10 + 5U) / 10U,
							   UINT8_MAX);

				if (epoch_hr_min == 0 || bpm < epoch_hr_min) {
					epoch_hr_min = bpm;
				}
				if (bpm > epoch_hr_max) {
					epoch_hr_max = bpm;
				}
			}
			spot_feed_hr(bpm_x10);
			ble_notify_hr((uint16_t)((bpm_x10 + 5U) / 10U),
				      hrm_rr_ms, hrm_rr_n);
			hrm_rr_n = 0;
			LOG_INF("dc %d  ac %d  PI %d.%d%%  HR %u.%u bpm %s",
				dc, amp, pi / 10, pi % 10,
				bpm_x10 / 10U, bpm_x10 % 10U,
				ble_is_connected() ? "[BLE]" : "");
		} else {
			hrm_rr_n = 0;
			LOG_INF("dc %d  ac %d  PI %d.%d%%  (%s)", dc, amp,
				pi / 10, pi % 10,
				hr_finger_present(&hr_state)
					? "finger on, acquiring" : "no finger");
		}

		publish_all();
		win_count = 0;
	}
}

/*
 * Probe the PPG and keep the health flag honest.
 *
 * Boot used to sit here for up to 30 s (60 attempts, 500 ms apart) before
 * anything else ran, including BLE. A sensor that is absent at boot is now
 * simply recorded as absent and retried when it is actually needed.
 *
 * Feeds the watchdog per attempt, and that is not cheating: the loop is
 * bounded and making definite progress. It is slow for a specific reason --
 * every failing I2C transaction costs CONFIG_I2C_NRFX_TRANSFER_TIMEOUT
 * (500 ms), and one maxm86161_probe() can issue eight of them across its two
 * candidate addresses, so roughly 4 s per attempt on a stalled bus. Without a
 * feed here the watchdog would reset the board from inside the routine that
 * exists to recover it.
 */
static int ppg_probe(int attempts, int gap_ms)
{
	for (int i = 1; i <= attempts; i++) {
		ring_wdt_feed();

		if (maxm86161_probe(&ppg, I2C_BUS) == 0) {
			ppg_present = true;
			ppg_fail_count = 0;
			subsystem_flags |= RING_FLAG_PPG_OK;
			return 0;
		}
		if (i < attempts) {
			k_msleep(gap_ms);
		}
	}

	ring_wdt_feed();
	ppg_present = false;
	subsystem_flags &= ~RING_FLAG_PPG_OK;
	return -ENODEV;
}

static int ppg_on(bool green_only)
{
	int err = regulator_enable(VLED_BOOST);

	if (err) {
		LOG_ERR("boost enable failed (%d)", err);
		return err;
	}

	k_msleep(20);

	/*
	 * Give a missing sensor another chance now that it is actually needed.
	 * With ppg_fail_count this also covers a part that wedged mid-run, not
	 * just one that was already dead at boot.
	 *
	 * ONE attempt, not two. On a stalled bus each attempt costs up to 4 s in
	 * I2C timeouts, and retrying 50 ms after eight consecutive timeouts tells
	 * you nothing the next measurement window will not.
	 */
	if (!ppg_present && ppg_probe(1, 0) != 0) {
		(void)regulator_disable(VLED_BOOST);
		return -ENODEV;
	}

	/*
	 * Latch the mode for this whole window. Red+IR and green are
	 * different FIFO layouts, so report() has to know which one it is
	 * decoding, and that answer must not change under it mid-window.
	 *
	 * A sleep wear check is always green, whatever the app asked for.
	 * Its verdict is read from hr_state, which a red/IR window never
	 * feeds, so an SpO2 wear check could only ever come back "could not
	 * look" -- and FINGER_DC_MIN, the one threshold behind the verdict,
	 * was measured on the green channel. It is also one LED instead of
	 * two, in the middle of the night.
	 *
	 * A workout window is green for the same reason: it exists to
	 * produce a heart rate, and every heart rate here comes from green.
	 * An SpO2 workout would price every minute as "no heart rate".
	 */
	spo2_window = !green_only && ble_spo2_mode();

	if (spo2_window) {
		err = maxm86161_start_spo2(&ppg, SPO2_IR_PA, SPO2_RED_PA);
	} else {
		err = maxm86161_start_ppg(&ppg, PPG_LED, ppg_led_pa);
	}

	if (err) {
		LOG_ERR("PPG start failed (%d)", err);
		(void)regulator_disable(VLED_BOOST);
		return err;
	}

	hr_init(&hr_state, SAMPLE_RATE_HZ);
	spo2_reset();
	hrm_rr_n = 0;

	return 0;
}

static void ppg_off(void)
{
	(void)maxm86161_leds_off(&ppg);
	(void)regulator_disable(VLED_BOOST);
#if BENCH_POWER_LED
	/* Boost stays up via the held enable in main(), so this relights. */
	(void)maxm86161_led_solid(&ppg, LEDC_LED1, BENCH_LED_PA);
#endif
	last_hr_x10 = 0;
}

/*
 * Undo the charge indicator on every way out of RING_CHARGING. Releases the
 * boost enable taken when the state was entered; a bench power LED, if one
 * is built in, relights on the enable it holds for itself.
 */
static void charge_led_off(void)
{
	if (!CHARGE_LED) {
		return;
	}

	(void)maxm86161_leds_off(&ppg);
	(void)regulator_disable(VLED_BOOST);
#if BENCH_POWER_LED
	(void)maxm86161_led_solid(&ppg, LEDC_LED1, BENCH_LED_PA);
#endif
}

/*
 * May the PMIC charge right now? See charge_guard.h.
 *
 * The nRF die is read fresh. The PPG die only when the red charge LED is
 * holding that part awake: shut down, it does not convert. Its conversion
 * is started on one PMIC poll and read on the next, so this never waits.
 */
static bool charge_temp_ok(int64_t now)
{
	static bool converting;
	static bool was_ok = true;
	int16_t mcu = (int16_t)(mpsl_temperature_get() * 25);
	int16_t skin = CHARGE_GUARD_NONE;
	bool ok;

	if (CHARGE_LED && state == RING_CHARGING) {
		if (converting) {
			int16_t c100;

			/*
			 * Exactly 0.00 C is what a part reset mid-conversion
			 * reads back. If it really is freezing the nRF die
			 * says so too.
			 */
			if (maxm86161_temp_read(&ppg, &c100) == 0 && c100 != 0) {
				skin = c100;
			}
		}
		converting = maxm86161_temp_start(&ppg) == 0;
	} else {
		converting = false;
	}

	ok = charge_guard_update(mcu, skin, now);
	if (ok != was_ok) {
		LOG_WRN("charge temperature %s: MCU %d, PPG %d (0.01 C)",
			ok ? "back in range" : "out of range, not charging",
			mcu, skin);
		was_ok = ok;
	}

	return ok;
}

static void slow_sense(void)
{
	uint8_t pct_of_reg;
	int mv = selftest_battery_mv(I2C_BUS, &pct_of_reg);

	if (mv > 0) {
		battery_mv = (uint16_t)mv;
		ota_set_battery_mv(battery_mv);
		/* BAS can only carry a percentage; the millivolts are the
		 * real number. See the note in selftest.h.
		 */
		ble_notify_battery(battery_gauge_pct(mv));
		LOG_INF("battery %d mV", mv);
	}

	/* See CONFIG_RING_GSR_STATUS: off in production. */
	if (IS_ENABLED(CONFIG_RING_GSR_STATUS)) {
		int g = selftest_gsr_mv();

		gsr_mv = (g >= 0) ? (int16_t)g : -1;
	} else {
		gsr_mv = -1;
	}
}

/*
 * Every accelerometer read, idle or measuring: the history's motion share
 * and a running spot reading's stillness test. Time-weighted, because the
 * poll runs 5x faster while the ring moves and counting reads would make
 * every epoch look restless. A gap (charging, a failed read) is charged
 * at most one second.
 */
static void note_motion(int mg, int64_t now)
{
	static int64_t last_read;
	int64_t dt = now - last_read;
	bool moving = abs(mg - 1000) > STEP_MOTION_MG;

	last_read = now;
	if (dt < 0 || dt > 1000) {
		dt = 1000;
	}

	epoch_imu_ms += (uint32_t)dt;
	if (moving) {
		epoch_motion_ms += (uint32_t)dt;
	}
	spot_feed_motion(moving);
}

/*
 * Close the spot reading the window was taking. `usable` is false when the
 * window ended some other way than running its course -- a charger, a
 * dead PPG, ship mode -- and spot.c then retries it sooner.
 */
static void finish_spot(int64_t now, bool usable)
{
	struct spot_result r;

	if (spot_active() == SPOT_NONE) {
		return;
	}

	spot_end(now, hrv_session_rmssd_x10(&spot_hrv),
		 (uint8_t)MIN(hrv_session_diffs(&spot_hrv), UINT8_MAX),
		 usable && !calories_workout_active(), &r);

	last_spot = r;
	last_spot_uptime_s = (uint32_t)(now / 1000);

	/* A hot-flash reading is not a resting one; its heart rate is
	 * already in the epoch's hr fields. A manual one is an awake
	 * reading like a day one, and goes in the record as one.
	 */
	if (r.valid && r.kind != SPOT_HOT_FLASH) {
		epoch_spot = r;
		epoch_spot_breathing = r.kind == SPOT_MANUAL &&
				       spot_manual_reason == SPOT_REASON_BREATHING;
	}

	LOG_INF("spot %s: HR %u, RMSSD %u ms over %u, motion %u%% -> %s",
		r.kind == SPOT_NIGHT ? "night" : r.kind == SPOT_DAY ? "day"
		: r.kind == SPOT_MANUAL ? "manual" : "hot flash",
		r.hr_bpm, r.rmssd_ms, r.beats, r.motion_pct,
		r.valid ? "kept" : "rejected");

	publish_wellness();
}

/*
 * Write one history record per CONFIG_RING_HISTORY_EPOCH_S.
 *
 * Called on every pass, not just when a record is due: the charging,
 * asleep and workout flags mean "at any point in the epoch", so every pass
 * has to be looked at. The worn flag is set where a window finds a finger.
 *
 * BLOCKING: history_append() erases a 4 kB page (~85 ms, a little more
 * with the radio's flash timeslots) once every 128 records -- 10.7 hours
 * at the default epoch -- and otherwise writes 32 bytes.
 */
static void history_epoch(int64_t now, int64_t *next_epoch,
			  uint32_t *steps_at_epoch)
{
	if (state == RING_CHARGING) {
		epoch_flags |= HIST_FLAG_CHARGING;
	}
	if (sleep_is_asleep()) {
		epoch_flags |= HIST_FLAG_ASLEEP;
	}
	if (calories_workout_active()) {
		epoch_flags |= HIST_FLAG_WORKOUT;
	}
	if (thermo_in_hot_flash()) {
		epoch_flags |= HIST_FLAG_HOT_FLASH;
	}

	if (now < *next_epoch) {
		return;
	}

	*next_epoch = now + HISTORY_EPOCH_MS;

	uint32_t steps_now = steps_count();
	/* Clamped: opcode 0x07 can zero the counter mid-epoch. */
	uint32_t steps = (steps_now >= *steps_at_epoch)
			 ? steps_now - *steps_at_epoch : 0;
	uint32_t hr_bpm = (epoch_hr_count > 0)
			  ? (epoch_hr_sum_x10 / epoch_hr_count + 5U) / 10U : 0;
	/*
	 * RMSSD is a rolling window that keeps its last value between
	 * windows, so it is only recorded for an epoch that saw beats --
	 * otherwise every quiet epoch would repeat the last one.
	 */
	uint32_t rmssd_ms = (epoch_hr_count > 0)
			    ? (hrv_rmssd_x10() + 5U) / 10U : 0;

	struct hist_record rec = {
		.hr_bpm = (uint8_t)MIN(hr_bpm, UINT8_MAX),
		.hr_min_bpm = epoch_hr_min,
		.hr_max_bpm = epoch_hr_max,
		.rmssd_ms = (uint8_t)MIN(rmssd_ms, UINT8_MAX),
		.steps = (uint16_t)MIN(steps, UINT16_MAX),
		.temp_c100 = epoch_temp_count
			     ? (int16_t)(epoch_temp_sum / epoch_temp_count)
			     : HIST_TEMP_NONE,
		.skin_c100 = epoch_skin_count
			     ? (int16_t)(epoch_skin_sum / epoch_skin_count)
			     : HIST_TEMP_NONE,
		.rest_hr_bpm = epoch_spot.hr_bpm,
		.rest_rmssd_ms = epoch_spot.rmssd_ms,
		.rest_beats = epoch_spot.beats,
		.temp_rise_c10 = thermo_take_peak_rise_c10(),
		/* 255: no accelerometer reads at all, as on the charger. */
		.motion_pct = epoch_imu_ms
			      ? (uint8_t)((uint64_t)epoch_motion_ms * 100U /
					  epoch_imu_ms)
			      : 255U,
		.battery_20mv = (uint8_t)MIN(battery_mv / 20U, UINT8_MAX),
		.flags = epoch_flags,
		.hot_flashes = epoch_hot_flashes,
	};

	if (epoch_spot.kind == SPOT_NIGHT) {
		rec.flags |= HIST_FLAG_SPOT_NIGHT;
	} else if (epoch_spot.kind == SPOT_DAY ||
		   epoch_spot.kind == SPOT_MANUAL) {
		rec.flags |= HIST_FLAG_SPOT_DAY;
		/* An app can keep a breathing exercise out of its stress
		 * baseline by this, even after a reinstall lost its own log.
		 */
		if (epoch_spot.kind == SPOT_MANUAL) {
			rec.flags2 |= HIST_FLAG2_SPOT_MANUAL;
		}
		if (epoch_spot_breathing) {
			rec.flags2 |= HIST_FLAG2_SPOT_BREATHING;
		}
	}

	*steps_at_epoch = steps_now;
	epoch_hr_sum_x10 = 0;
	epoch_hr_count = 0;
	epoch_flags = 0;
	epoch_hr_min = 0;
	epoch_hr_max = 0;
	epoch_temp_sum = 0;
	epoch_temp_count = 0;
	epoch_skin_sum = 0;
	epoch_skin_count = 0;
	epoch_imu_ms = 0;
	epoch_motion_ms = 0;
	epoch_hot_flashes = 0;
	memset(&epoch_spot, 0, sizeof(epoch_spot));
	epoch_spot_breathing = false;

	int err = history_append(&rec);

	if (err) {
		LOG_WRN("history: epoch not stored (%d)", err);
	}
}

/*
 * Why did we just boot?
 *
 * On a sealed board with awkward SWD access this is often the only thing
 * separating "someone plugged the charger in" from "the firmware crashed
 * and something reset it". The nRF latches the cause across the reset;
 * clear it afterwards so the next boot reports its own reason rather than
 * an accumulated history.
 *
 * This is also the readout for the watchdog: wdt.c installs no callback,
 * because the nRF fires its TIMEOUT event only ~61 us before the reset
 * lands, which is not enough to get a line out over RTT.
 */
static void report_reset_cause(void)
{
	uint32_t cause = 0;

	if (hwinfo_get_reset_cause(&cause) != 0) {
		return;
	}

	(void)hwinfo_clear_reset_cause();

	if (cause & RESET_WATCHDOG) {
		/*
		 * Deliberately does not quote the timeout: that symbol only
		 * exists when CONFIG_RING_WATCHDOG is set, and naming it here
		 * made a watchdog-disabled build fail to compile.
		 */
		LOG_WRN("reset cause: WATCHDOG (0x%08x) -- the main loop stopped "
			"feeding it", cause);
	} else if (cause & RESET_SOFTWARE) {
		LOG_WRN("reset cause: SOFTWARE (0x%08x) -- fatal error handler "
			"or sys_reboot", cause);
	} else {
		LOG_INF("reset cause: 0x%08x%s%s%s%s", cause,
			(cause & RESET_POR) ? " power-on" : "",
			(cause & RESET_PIN) ? " pin" : "",
			(cause & RESET_DEBUG) ? " debug" : "",
			(cause & RESET_LOW_POWER_WAKE) ? " lp-wake" : "");
	}
}

int main(void)
{
	int64_t next_pmic = 0;
	int64_t next_window = 0;
	int64_t next_slow = 0;
	int64_t next_imu_retry = 0;
	int64_t next_activity_min = 0;
	int64_t next_gsr_sample = 0;
	int64_t next_history = 0;
	uint32_t steps_at_epoch = 0;
	int64_t window_started = 0;
	int64_t last_motion = 0;
	int64_t last_step_motion = 0;
	uint32_t steps_at_last_min = 0;
	bool waiting_for_finger = false;
	/* True while the open window exists only to sample wear for sleep.c --
	 * it runs short and must not be mistaken for the ring being handled.
	 * See the last_motion guard in RING_MEASURING.
	 */
	bool wear_check_window = false;
	/* Last time an open window saw a finger; see WORKOUT_NO_FINGER_MS. */
	int64_t last_finger_seen = 0;
	int64_t next_temp = 0;
	/* SKIN_TEMP_AT_MS: 0 not yet, 1 converting, 2 done this window. */
	int skin_temp_step = 0;
	int skin_temp_polls = 0;

	LOG_INF("ring firmware starting");
	report_reset_cause();

	if (!device_is_ready(I2C_BUS) || !device_is_ready(VLED_BOOST)) {
		LOG_ERR("i2c0 or boost regulator not ready");
		return -ENODEV;
	}

	/* Boost up briefly so the MAXM86161 can be found and identified. */
	(void)regulator_enable(VLED_BOOST);
	k_msleep(200);

	/*
	 * Which I2C line is down?
	 *
	 * R1/R2 pull SDA and SCL to 1V8, so an idle healthy bus reads 1 on
	 * both. Reading P0.IN costs no bus traffic and works even when every
	 * transaction times out -- which is exactly when you need to know
	 * whether a line is being held low, and which one.
	 *
	 *   SDA = U5.10 = P0.20,  SCL = U5.11 = P0.14
	 *
	 * nRF52833 P0.IN is at 0x50000000 + 0x510.
	 */
	uint32_t in = *(volatile uint32_t *)0x50000510UL;
	int sda = (in >> 20) & 1U;
	int scl = (in >> 14) & 1U;

	LOG_INF("BUS   idle levels: SDA(P0.20)=%d SCL(P0.14)=%d  -> %s", sda,
		scl, (sda && scl) ? "both released, bus looks healthy"
		: (!sda && !scl) ? "BOTH HELD LOW -- shorted rail or GND bridge"
		: !sda ? "SDA HELD LOW -- stuck slave or bridge on U5.10"
		       : "SCL HELD LOW -- bridge on U5.11 (no slave can do this)");

	/*
	 * Did recovery actually free the line? Nine SCL pulses release a slave
	 * that latched mid-byte, but nothing here ever checked, so a failed
	 * recovery has been indistinguishable from a dead bus. Retry a few
	 * times -- a slave stuck late in a byte can need more than one pass --
	 * and report the level after each.
	 */
	for (int try = 1; try <= 5; try++) {
		int err_rec = i2c_recover_bus(I2C_BUS);

		in = *(volatile uint32_t *)0x50000510UL;
		sda = (in >> 20) & 1U;
		scl = (in >> 14) & 1U;

		LOG_INF("BUS   recover %d: rc=%d -> SDA=%d SCL=%d", try, err_rec,
			sda, scl);

		if (sda && scl) {
			LOG_INF("BUS   released after %d recovery pass(es)", try);
			break;
		}
		k_msleep(5);
	}

	if (!sda) {
		LOG_ERR("BUS   SDA still low after recovery -- not a latched "
			"slave; suspect a bridge from U5.10/SDA to GND");
	}

	/*
	 * BLE before the sensors.
	 *
	 * Boot used to spend up to 30 s retrying the MAXM86161 probe (60
	 * attempts, 500 ms apart) before bt_enable() was even reached, so a
	 * board with a sensor fault was also invisible to the phone -- two
	 * problems presenting as one, with no way to read status until the
	 * sensor was fixed. The radio does not touch the I2C bus, so it goes
	 * first and the sensors settle behind it.
	 */
	ble_set_control_cbs(&control_cbs);

	/*
	 * Before the radio comes up, so no firmware-update command can
	 * arrive before the hooks that keep it out of the history log.
	 */
	ota_init();

	/*
	 * ble_start()'s return used to be discarded, which made the one
	 * failure that matters completely silent: settings_load() failing
	 * leaves the stack unfinalised, advertising never starts, and the
	 * ring looks like a board with a flat battery. There is no way to
	 * report it over BLE -- BLE is what failed -- so it goes to the log
	 * loudly, and on a bench build to the red LED as well.
	 */
	int ble_rc = ble_start();

	if (ble_rc) {
		LOG_ERR("BLE did not start (%d) -- no advertising, no app, no "
			"status; sensing continues blind", ble_rc);
	}

	/*
	 * Before the watchdog: the first boot of this layout formats the
	 * history partition, ~4 s of page erases. Every boot after that is a
	 * few milliseconds of scanning. A failure costs the history and
	 * nothing else -- appends then return -ENODEV and are logged.
	 */
	if (history_init() != 0) {
		LOG_ERR("history unavailable -- nothing will be stored while "
			"no phone is connected");
	}

	/*
	 * Three quick attempts, not sixty slow ones. ppg_on() re-probes when a
	 * window opens, so a sensor that is late or briefly wedged is no longer
	 * written off until the next reset.
	 */
	if (ppg_probe(3, 100) != 0) {
		LOG_WRN("MAXM86161 not responding at boot -- will retry when a "
			"measurement window opens");
	}

#if defined(CONFIG_RING_BENCH)
	/*
	 * Three red blinks when BLE failed to start, so the failure is
	 * visible on a bench with no debugger attached.
	 *
	 * Deliberately here rather than beside the LOG_ERR above: the LED is
	 * driven through the MAXM86161, and up there the part has not been
	 * probed yet, so `ppg` still holds no I2C address and the blink would
	 * go nowhere. The boost is already up from the boot probe. This runs
	 * before ring_wdt_start(), so the ~1.5 s it costs is not charged to
	 * any watchdog budget.
	 */
	if (ble_rc) {
		for (int i = 0; i < 3; i++) {
			(void)maxm86161_indicate(&ppg, LEDC_LED3, 300);
			k_msleep(200);
		}
	}
#endif

	/*
	 * Load-bearing, not a diagnostic. Without this the charge current is
	 * left at the 10 mA power-up default and TS_EN blocks charging
	 * outright. It used to sit inside the self-test suite; selftest_run()
	 * below is bench-only and compiles to nothing in a production build,
	 * which would have taken charging with it.
	 */
	if (pmic_configure(I2C_BUS) == 0) {
		subsystem_flags |= RING_FLAG_PMIC_OK;
	}

	selftest_run(I2C_BUS);

	if (imu_init(I2C_BUS) == 0) {
		imu_ready = true;
		subsystem_flags |= RING_FLAG_IMU_OK;
	}

	steps_init();
	sleep_init();
	calories_init();

	/*
	 * After calories_init(), which would otherwise put the default back.
	 * The value itself was delivered by settings_load() inside
	 * ble_start() above; if BLE failed to start there is none, and the
	 * default stands until the app sends one.
	 */
	{
		uint16_t saved;

		if (profile_saved_weight(&saved)) {
			calories_set_weight(saved);
			LOG_INF("body weight restored: %u.%u kg",
				calories_weight_kg_x10() / 10U,
				calories_weight_kg_x10() % 10U);
		}

		uint8_t age, sex;

		if (profile_saved_body(&age, &sex)) {
			calories_set_body(age, sex);
			LOG_INF("age and sex restored: %u, code %u",
				calories_age_years(), calories_sex());
		}
	}

	hrv_init();
	spo2_init();
	thermo_init();
	charge_guard_init();
	spot_init();

	/* Nothing to measure yet: shut the optics down and wait for motion. */
	ppg_off();

#if BENCH_POWER_LED
	/*
	 * This enable is deliberately never released, so VLED survives every
	 * ppg_off() and state change and the indicator cannot go dark while
	 * the board is alive.
	 */
	(void)regulator_enable(VLED_BOOST);
	k_msleep(20);
	(void)maxm86161_led_solid(&ppg, LEDC_LED1, BENCH_LED_PA);
	LOG_WRN("BENCH_POWER_LED on: green held solid, boost never sleeps");
#endif

	(void)imu_arm_wake(WAKE_THRESHOLD_MG);
	last_motion = k_uptime_get();
	/* Same assumption last_motion makes: the ring was just handled. Left
	 * at 0 this would instead depend on how long boot happened to take.
	 */
	last_step_motion = k_uptime_get();
	next_window = k_uptime_get() + (HR_CONTINUOUS ? 0 : measure_period_ms);

	if (HR_CONTINUOUS) {
		LOG_WRN("HR_CONTINUOUS test build: PPG and boost run "
			"permanently, HRS notifies every second -- not for use");
	}

	/*
	 * A minute from now, not immediately. The other periodic timers start
	 * at 0 so their first poll happens on the first pass, which is right
	 * for a poll and wrong for an accumulator: firing at boot would credit
	 * a minute of resting calories to a minute that has not happened.
	 */
	next_activity_min = k_uptime_get() + 60000;

	/* Same reasoning: the first record covers a full epoch. */
	next_history = k_uptime_get() + HISTORY_EPOCH_MS;

	/*
	 * Watchdog last, once every subsystem has had its chance.
	 *
	 * On the nRF52833 the watchdog cannot be stopped once started -- there
	 * is no STOP task on this part, only a power-on reset clears it. Arming
	 * it before this point would turn any slow or failing init into a
	 * reboot loop, on a board that is already awkward to reflash.
	 */
	(void)ring_wdt_start();

	LOG_INF("state -> %s", state_name[state]);

	while (1) {
		int64_t now = k_uptime_get();

		/*
		 * Fed from this loop only -- never from a timer or a separate
		 * thread, which would keep the board alive while this loop was
		 * wedged, precisely the failure the watchdog exists to catch.
		 *
		 * BLOCKING AUDIT -- keep this current, because exceeding the
		 * timeout reboots a board that is merely slow.
		 *
		 * What dominates is NOT the k_msleep() calls, it is I2C timeouts:
		 * CONFIG_I2C_NRFX_TRANSFER_TIMEOUT is 500 ms and every transaction
		 * on a stalled bus costs the full amount. An earlier version of
		 * this comment counted only the sleeps, concluded "3x margin", and
		 * missed that one pass could reach ~10 s.
		 *
		 * Feed points, so the longest UN-FED span is what matters:
		 *   here, at the top of every pass
		 *   after the charger block  (it holds the 3 s LED indication)
		 *   after slow_sense()       (~1.3 s: battery reads + GSR settle)
		 *   inside ppg_probe(), per attempt (~4 s each on a stalled bus)
		 *
		 * Longest un-fed span, stalled bus:
		 *   charger attach  : ~0.5 s pmic + 3.0 s indicate        = 3.5 s
		 *   window opening  : ~0.5 s imu + 4.0 s one probe attempt = 4.5 s
		 *   measuring       : ~0.5 s failed FIFO read
		 *                     + ~0.5 s ppg_off() on the 5th failure,
		 *                       doubled under BENCH (led_solid too) = 1.5 s
		 *   measuring, pedometer feed: the imu_magnitude_mg() call added
		 *                     for steps/sleep tracking is skipped by the
		 *                     `break` on the 5th-failure path above, so
		 *                     it never stacks with ppg_off() in the same
		 *                     pass. On its own: ~0.5 s FIFO + ~0.5 s this
		 *                     read = 1.0 s, under the 1.5 s figure above.
		 *   GSR stream start: 0.8 s settle inside gsr_stream_start(),
		 *                     once per stream, fed straight after
		 *   idle, IMU retry : ~1.5 s imu_init() (fed straight after)
		 *
		 * ~4.5 s against the 10 s budget. Both ppg_off() and imu_init()
		 * stop at their first failed write rather than grinding through
		 * every register, which is what keeps those two bounded.
		 *
		 * The sleep wear check adds no new blocking call and does not
		 * move this number. It opens a window through the same ppg_on()
		 * already counted on the "window opening" line, and everything
		 * it adds on top -- sleep_wear_check_due(), sleep_note_wear*(),
		 * hr_finger_present() -- is arithmetic on values already in RAM,
		 * with no I2C behind any of it. What it does change is how OFTEN
		 * that 4.5 s worst case can be reached: a window can now open
		 * while the ring is still, which STILL_TIMEOUT_MS previously
		 * ruled out. Same peak, more chances at it.
		 *
		 * profile_service() writes flash at most once a minute, and only
		 * after the app changes the weight. A settings write is
		 * normally well under a millisecond; the worst case is NVS
		 * garbage-collecting a sector first, one 4 kB page erase of
		 * roughly 85 ms on nRF52, stretched somewhat by the radio's
		 * flash timeslots. Not a new line above -- it is two orders of
		 * magnitude below the margin -- but it is a blocking call, so
		 * it is recorded here.
		 *
		 * history_epoch() is the same order of cost: one page erase,
		 * ~85 ms, once every 128 records, and a 32-byte write
		 * otherwise. Recorded here for the same reason.
		 *
		 * The temperature sample is ~50 us with no I2C. The sensor-face
		 * temperature is two or three MAXM86161 register accesses once
		 * per window, and only on a pass whose FIFO read just succeeded,
		 * so a stalled bus fails the FIFO first and never reaches them.
		 *
		 * Add a blocking call longer than the remaining margin and either
		 * put a feed beside it or raise CONFIG_RING_WATCHDOG_TIMEOUT_MS.
		 */
		ring_wdt_feed();

		/* Keep the wall clock where a soft reset will not clear it. */
		history_clock_save();

		/* Advertising and connection-interval power management. */
		ble_service(now);

		/*
		 * --- activity control, checked in every state ---
		 *
		 * The only place steps_reset()/sleep_reset()/calories_reset()/
		 * calories_set_weight() are called -- see the comment above
		 * activity_reset_pending's declaration for why the BLE
		 * callbacks only set these instead of calling straight in.
		 */
		if (atomic_cas(&activity_reset_pending, 1, 0)) {
			/* steps_reset() first: sleep_reset() re-snapshots the
			 * step count and would otherwise keep a snapshot from
			 * before the counter was zeroed.
			 */
			steps_reset();
			sleep_reset();
			calories_reset();
			steps_at_last_min = 0;
			steps_at_epoch = 0;
			LOG_INF("activity counters reset (app request)");
		}

		{
			uint16_t w = (uint16_t)atomic_set(&pending_weight_kg_x10, 0);

			if (w != 0) {
				calories_set_weight(w);
				LOG_INF("body weight set: %u.%u kg (app request)",
					w / 10U, w % 10U);
				/* The clamped value, not the request. */
				profile_note_weight(calories_weight_kg_x10());
			}
		}

		{
			atomic_val_t b = atomic_set(&pending_body, 0);

			if (b & BODY_PENDING) {
				calories_set_body((uint8_t)(b >> 8), (uint8_t)b);
				LOG_INF("age %u, sex code %u (app request)",
					calories_age_years(), calories_sex());
				profile_note_body(calories_age_years(),
						  calories_sex());
			}
		}

		{
			atomic_val_t req = atomic_set(&workout_request, -1);

			if (req == WORKOUT_NONE && calories_workout_active()) {
				calories_workout_stop();
				workout_end_reason = WORKOUT_END_APP;
				LOG_INF("workout stopped (app request)");
				publish_all();
			} else if (req > WORKOUT_NONE && state == RING_CHARGING) {
				/* Nothing to measure on a charger. */
				LOG_WRN("workout refused: ring is charging");
			} else if (req > WORKOUT_NONE) {
				if (!calories_workout_active()) {
					workout_started_ms = now;
					workout_end_reason = WORKOUT_END_NONE;
				}
				calories_workout_start((uint8_t)req);
				LOG_INF("workout started, type %d (app request)",
					(int)req);
				publish_all();
			}

			if (calories_workout_active() &&
			    (now - workout_started_ms) > WORKOUT_MAX_MS) {
				calories_workout_stop();
				workout_end_reason = WORKOUT_END_TIME_LIMIT;
				LOG_WRN("workout stopped: four hours with no stop "
					"from the app");
				publish_all();
			}
		}

		/* Rate-limited; a no-op unless a new profile value is waiting. */
		profile_service(now);

		/*
		 * A no-op unless a firmware upload owns the history partition.
		 * Handing it back formats it: ~4 s of page erases, fed inside
		 * format(), once per abandoned upload.
		 */
		ota_service(now);
		ring_wdt_feed();

		/* --- raw GSR stream, checked in every state --- */
		service_gsr_stream(now, &next_gsr_sample);
		ring_wdt_feed();	/* the start path holds 800 ms */

		/*
		 * --- ship mode, on request (control opcode 0x0C) ---
		 *
		 * Optics and the boost off first, so nothing is lit or drawing
		 * when the battery goes. On battery the PMIC write is the last
		 * thing that runs; on a charger the ring carries on until it is
		 * unplugged, so stop polling the PMIC -- pmic_service() would
		 * park CD low for charging, and ship mode needs CD high.
		 */
		/*
		 * --- PPG tune and TX power, on request (opcodes 0x10, 0x11) ---
		 *
		 * A green window already running is restarted, so a sweep sees
		 * each setting within one pass instead of at the next window.
		 * That re-primes the beat detector: the first ~10 s after a
		 * change carry no heart rate. An SpO2 window is left alone; the
		 * tune never applies to it.
		 */
		{
			atomic_val_t t = atomic_set(&ppg_tune_request, 0);

			if (t & REQ_PENDING) {
				struct maxm86161_ppg_tune tune = {
					.led_rge = (uint8_t)((t >> 8) & 0x0F),
					.adc_rge = (uint8_t)((t >> 12) & 0x0F),
					.avg_log2 = (uint8_t)((t >> 16) & 0x0F),
				};

				if (maxm86161_set_ppg_tune(&tune) != 0) {
					LOG_WRN("PPG tune refused: out of range");
				} else {
					ppg_led_pa = (uint8_t)t;
					if (state == RING_MEASURING && !spo2_window) {
						int rc = maxm86161_start_ppg(
							&ppg, PPG_LED, ppg_led_pa);

						if (rc) {
							LOG_ERR("PPG restart after tune "
								"failed (%d)", rc);
						}
						hr_init(&hr_state, SAMPLE_RATE_HZ);
					}
				}
			}

			atomic_val_t p = atomic_set(&tx_power_request, 0);

			if (p & REQ_PENDING) {
				int8_t want = (int8_t)(uint8_t)p;
				int8_t got = 0;
				int rc = ble_set_tx_power(want, &got);

				if (rc) {
					LOG_WRN("TX power %d dBm failed (%d)", want,
						rc);
				} else {
					LOG_INF("TX power now %d dBm (asked %d)", got,
						want);
				}
			}
		}

		/* --- spot schedule and hot-flash settings (0x12, 0x13) --- */
		{
			atomic_val_t c = atomic_set(&spot_cfg_request, 0);

			if (c & SPOT_REQ_PENDING) {
				struct spot_config cfg = {
					.night_min = (uint16_t)(c & 0x3FF),
					.day_min = (uint16_t)((c >> 10) & 0x3FF),
					.window_s = (uint16_t)((c >> 20) & 0x3FF),
				};

				if (spot_set_config(&cfg) != 0) {
					LOG_WRN("spot schedule refused");
				}
			}

			atomic_val_t h = atomic_set(&hot_flash_request, 0);

			if (h & REQ_PENDING) {
				if (thermo_set_config((uint8_t)h,
						      (uint8_t)(h >> 8)) != 0) {
					LOG_WRN("hot-flash settings refused");
				}
				publish_wellness();
			}

			atomic_val_t want = atomic_set(&spot_now_request, 0);

			if (want != 0) {
				if (state == RING_CHARGING) {
					/* Nothing to measure on a charger; the
					 * app sees no Wellness "running" bit.
					 */
					LOG_WRN("spot reading refused: charging");
				} else {
					/* The last press decides, if two come
					 * before the reading finishes.
					 */
					spot_manual_reason = (uint8_t)(want - 1);
					spot_request_now();
				}
			}
		}

		if (atomic_cas(&ship_request, 1, 0) && !shipping) {
			LOG_WRN("ship mode: optics off, disconnecting battery");
			if (state == RING_MEASURING) {
				ppg_off();
				state = RING_IDLE;
			} else if (state == RING_CHARGING) {
				charge_led_off();
			}

			int ship_rc = pmic_ship_mode(I2C_BUS);

			if (ship_rc) {
				LOG_ERR("ship mode: PMIC write failed (%d), "
					"staying on", ship_rc);
			} else {
				shipping = true;
				LOG_WRN("ship mode armed: off now on battery, or "
					"when the charger is unplugged. Plug the "
					"charger in to wake it.");
			}
		}

		/* --- charger, checked in every state --- */
		if (now >= next_pmic && !shipping) {
			bool charging = false;
			int pmic_rc = pmic_service(I2C_BUS, charge_temp_ok(now),
						   &charging);

			next_pmic = now + PMIC_POLL_MS;

			if (pmic_rc != 0) {
				/*
				 * Unreachable. Report it and change nothing else.
				 *
				 * `charging` is still its false initialiser here,
				 * and acting on that reads as "charger removed":
				 * the ring would leave RING_CHARGING and start the
				 * PPG and the 5 V boost while still sitting on a
				 * 20 mA charger -- the one thing that state exists
				 * to prevent. A single transient -116 on this
				 * board's bus was enough to trigger it.
				 *
				 * A value that could not be read must not move the
				 * state machine.
				 */
				subsystem_flags &= ~RING_FLAG_PMIC_OK;

				/*
				 * ...but do not park here forever. The only exit
				 * from RING_CHARGING is a successful poll saying
				 * "not charging", so a PMIC that never answers
				 * again would strand the ring with the optics off
				 * and nothing to re-evaluate it -- while the PPG
				 * and IMU might be perfectly healthy. After 30 s
				 * the charger can no longer be confirmed, and idle
				 * is the better guess.
				 */
				if (pmic_fail_count < PMIC_FAIL_LIMIT) {
					pmic_fail_count++;

					if (pmic_fail_count == PMIC_FAIL_LIMIT &&
					    state == RING_CHARGING) {
						LOG_WRN("PMIC unreachable for %u s -- "
							"leaving charging state, "
							"charger can no longer be "
							"confirmed",
							(PMIC_FAIL_LIMIT *
							 PMIC_POLL_MS) / 1000U);
						charge_led_off();
						state = RING_IDLE;
						next_window = now;
						publish_all();
					}
				}
			} else {
				pmic_fail_count = 0;

				/*
				 * Report what is actually true. This flag used to
				 * be set unconditionally, right next to a call
				 * whose only return value was "charging" -- so an
				 * unreachable PMIC and a healthy battery-powered
				 * board both came out as "PMIC OK, not charging"
				 * and the app believed it.
				 */
				subsystem_flags |= RING_FLAG_PMIC_OK;

				if (charging && state != RING_CHARGING) {
					if (state == RING_MEASURING) {
						ppg_off();
					}
					spot_drop_pending();
					if (calories_workout_active()) {
						calories_workout_stop();
						workout_end_reason =
							WORKOUT_END_CHARGER;
						LOG_INF("workout stopped: charger "
							"attached");
					}
					LOG_INF("state -> %s",
						state_name[RING_CHARGING]);
					worn_verdict = false;
					(void)regulator_enable(VLED_BOOST);
					k_msleep(20);
					if (CHARGE_LED) {
						/*
						 * Red until the charger comes off.
						 * This boost enable is held, and
						 * charge_led_off() releases it.
						 */
						(void)maxm86161_led_solid(
							&ppg, LEDC_LED3,
							CHARGE_LED_PA);
					} else {
						(void)maxm86161_indicate(
							&ppg, LEDC_LED3, 3000);
						(void)regulator_disable(VLED_BOOST);
#if BENCH_POWER_LED
						/* indicate() ends in leds_off;
						 * relight.
						 */
						(void)maxm86161_led_solid(
							&ppg, LEDC_LED1,
							BENCH_LED_PA);
#endif
					}
					state = RING_CHARGING;
					publish_all();
				} else if (!charging &&
					   state == RING_CHARGING) {
					LOG_INF("state -> %s",
						state_name[RING_IDLE]);
					charge_led_off();
					state = RING_IDLE;
					next_window = now;
					publish_all();
				}
			}
		}

		/* The charger block above can hold the LED on for 3 s. */
		ring_wdt_feed();

		/* --- battery and GSR, slow and cheap to skip --- */
		if (now >= next_slow && state != RING_CHARGING) {
			slow_sense();
			next_slow = now + SLOW_SENSE_MS;
			publish_all();

			/* Battery reads plus the 800 ms GSR settle. */
			ring_wdt_feed();
		}

		/*
		 * --- calories, once a minute ---
		 *
		 * steps_update()/sleep_feed() run inline wherever the IMU is
		 * already being read (below); calories only needs how many
		 * steps that left behind since the last tick, which is an
		 * average over the minute rather than a sample of whatever was
		 * happening at the instant it fired. No I2C traffic here, so no
		 * watchdog feed is needed beside it.
		 */
		if (now >= next_activity_min) {
			uint32_t steps_now = steps_count();

			/*
			 * Not while charging. The ring reads no accelerometer
			 * in that state, so steps and sleep already stop dead;
			 * accruing resting calories through a two-hour charge
			 * would credit ~147 kcal at 70 kg to a wearer the ring
			 * has no reason to believe is wearing it, and would
			 * contradict the rule sleep.c applies to the very same
			 * gap. The deadline still moves, so coming off the
			 * charger does not fire a catch-up burst.
			 */
			/*
			 * The minute's mean heart rate, or 0 when too few of
			 * its seconds had one. Ignored outside a workout.
			 */
			uint16_t minute_hr_x10 =
				(minute_hr_count >= WORKOUT_HR_MIN_SECONDS)
				? (uint16_t)(minute_hr_sum_x10 / minute_hr_count)
				: 0;

			minute_hr_sum_x10 = 0;
			minute_hr_count = 0;

			if (state != RING_CHARGING) {
				/* Clamped: the control characteristic can zero
				 * the step counter between two ticks, and
				 * unsigned, that wraps.
				 */
				calories_update_minute_hr(
					steps_now >= steps_at_last_min
					? steps_now - steps_at_last_min : 0,
					minute_hr_x10);

				if (calories_workout_active()) {
					struct calories_workout w;

					calories_workout_get(&w);
					LOG_INF("workout: min %u, HR %u.%u, "
						"%u.%03u kcal (%u HR / %u rest "
						"/ %u fallback)", w.minutes,
						minute_hr_x10 / 10U,
						minute_hr_x10 % 10U,
						w.kcal_x1000 / 1000U,
						w.kcal_x1000 % 1000U,
						w.hr_minutes, w.rest_minutes,
						w.fallback_minutes);
					publish_workout();
				}
			}

			steps_at_last_min = steps_now;
			next_activity_min = now + 60000;

			log_activity();
			publish_wellness();
		}

		/* --- temperature and hot flashes, every THERMO_SAMPLE_MS --- */
		if (!shipping && now >= next_temp) {
			int16_t t = (int16_t)(mpsl_temperature_get() * 25);
			bool was_in_flash = thermo_in_hot_flash();

			next_temp = now + THERMO_SAMPLE_MS;
			if (epoch_temp_count < UINT16_MAX) {
				epoch_temp_sum += t;
				epoch_temp_count++;
			}

			thermo_feed(t, now, worn_verdict,
				    state == RING_CHARGING ||
				    calories_workout_active(),
				    sleep_is_asleep());

			if (thermo_take_hot_flash_start()) {
				epoch_flags |= HIST_FLAG_HOT_FLASH;
				if (epoch_hot_flashes < UINT8_MAX) {
					epoch_hot_flashes++;
				}
				int tc = thermo_temp_c100();
				int bc = thermo_baseline_c100();

				/* Sign apart: -0.50 would print as 0.50. */
				LOG_INF("hot flash: %s%d.%02d C, baseline "
					"%s%d.%02d C", tc < 0 ? "-" : "",
					abs(tc) / 100, abs(tc) % 100,
					bc < 0 ? "-" : "", abs(bc) / 100,
					abs(bc) % 100);
				spot_request_hot_flash();
			}
			if (thermo_in_hot_flash() != was_in_flash) {
				publish_wellness();
			}
		}

		/*
		 * --- history, every epoch ---
		 *
		 * Not once ship mode is armed: the ring is about to lose power
		 * and has nothing left to measure.
		 */
		if (!shipping) {
			history_epoch(now, &next_history, &steps_at_epoch);
		}

		/*
		 * Bench diagnostics. Both are no-ops in a production build --
		 * see Kconfig, CONFIG_RING_IMU_WAKE_DIAG and RING_GSR_MONITOR.
		 *
		 * Called in every state, not just idle: with a charger attached
		 * the ring parks in RING_CHARGING within ~56 ms of boot, which is
		 * precisely when the debug link is healthy enough to watch it, so
		 * an idle-only diagnostic can never be observed on the bench.
		 */
		imu_wake_diag();
		selftest_gsr_monitor();

		/*
		 * Every way out of a window but its normal close -- a charger, a
		 * PPG that stopped answering, ship mode -- lands here with a
		 * spot reading still marked open. Close it as unusable, or
		 * spot.c would wait on it for ever.
		 */
		if (state != RING_MEASURING) {
			finish_spot(now, false);
		}

		switch (state) {
		case RING_CHARGING:
			/* Skin conductance does not care that the ring is on
			 * a charger, so the stream keeps its cadence here.
			 */
			k_msleep(ble_gsr_streaming() ? GSR_STREAM_POLL_MS : 200);
			break;

		case RING_IDLE: {
			int mg;

			/*
			 * Retry a failed init before reading anything.
			 *
			 * A transient bus error during boot used to leave the IMU
			 * dead for the life of the session -- no wake-on-motion,
			 * ever -- exactly the "never recovers" problem that was
			 * fixed for the PPG. imu_init() is idempotent (WHO_AM_I,
			 * then CTRL3 and CTRL1; no reset, no destructive state), so
			 * calling it again is safe. Re-arm the wake interrupt too:
			 * a re-initialised part has forgotten it.
			 */
			if (!imu_ready && !imu_unrecoverable &&
			    now >= next_imu_retry) {
				next_imu_retry = now + IMU_RETRY_MS;

				if (imu_init(I2C_BUS) == 0) {
					imu_ready = true;
					imu_fail_count = 0;
					(void)imu_arm_wake(WAKE_THRESHOLD_MG);
					LOG_INF("IMU recovered, wake re-armed");
				}

				/* Up to three I2C timeouts on a stalled bus. */
				ring_wdt_feed();
			}

			/*
			 * Once the part is written off there is no retry
			 * left for a read to feed, so asking can only cost
			 * a full I2C timeout on every pass, for ever --
			 * the same waste RING_MEASURING already refuses to
			 * pay by gating its feed on imu_ready. Report it as
			 * the failed read it would have been, so each
			 * branch below takes the path it takes for one.
			 */
			mg = imu_unrecoverable ? -EIO : imu_magnitude_mg();

			/*
			 * Keep the IMU flag current, the way the PPG and PMIC flags
			 * now are -- it used to be set once at boot and never
			 * re-evaluated, so a cold joint on U4 (HANDOFF.md section 6)
			 * or a stuck SDA still reported the IMU as healthy.
			 *
			 * imu_ready matters as much as the read: a successful read
			 * only proves the bus works. An unconfigured part sitting in
			 * power-down answers reads and returns zeros, so testing the
			 * read alone would report a dead IMU as healthy -- the very
			 * thing this flag was made live to stop.
			 *
			 * KNOWN BEHAVIOUR -- a part that dies mid-run is
			 * re-initialised rather than merely reported:
			 * IMU_FAIL_LIMIT consecutive failed reads (~2 s at the
			 * 200 ms idle poll) clear imu_ready, and the retry block at
			 * the top of this case calls imu_init() again IMU_RETRY_MS
			 * later. This is the same recovery ppg_fail_count gives the
			 * PPG. Only counted while imu_ready is set -- once it is
			 * clear the retry path owns the device and there is nothing
			 * left to count down to.
			 *
			 * The retry is 60 s away, not immediate. Setting
			 * next_imu_retry to `now` here discarded the backoff
			 * entirely, and for the part this code exists to handle --
			 * one whose init succeeds and whose reads do not -- that is
			 * a two-second loop of init, ten failed reads, init, with no
			 * exit: roughly 6.5 s of I2C in every 10 s, for ever, on a
			 * bus that is already marginal.
			 *
			 * IMU_REINIT_LIMIT laps of that without a single good read
			 * in between is the split failure, and no further re-init is
			 * going to change it, so stop and say so once.
			 */
			if (imu_ready && mg < 0) {
				if (imu_fail_count < IMU_FAIL_LIMIT &&
				    ++imu_fail_count == IMU_FAIL_LIMIT) {
					imu_ready = false;
					next_imu_retry = now + IMU_RETRY_MS;

					if (imu_reinit_count < IMU_REINIT_LIMIT &&
					    ++imu_reinit_count == IMU_REINIT_LIMIT) {
						imu_unrecoverable = true;
						LOG_ERR("IMU unrecoverable: %d "
							"init-then-fail cycles of "
							"%d failed reads with no good "
							"read in between -- no further "
							"retries until reset",
							IMU_REINIT_LIMIT,
							IMU_FAIL_LIMIT);
					} else {
						LOG_WRN("IMU unresponsive after %d "
							"reads -- marking "
							"uninitialised, re-init in "
							"%u s", IMU_FAIL_LIMIT,
							IMU_RETRY_MS / 1000U);
					}
				}
			} else if (mg >= 0) {
				imu_fail_count = 0;
				imu_reinit_count = 0;
			}

			if (!imu_ready || mg < 0) {
				subsystem_flags &= ~RING_FLAG_IMU_OK;
			} else {
				subsystem_flags |= RING_FLAG_IMU_OK;
			}

			/* Gravity alone reads ~1000 mg; deviation is motion. */
			if (mg >= 0 && abs(mg - 1000) > STILL_MG) {
				last_motion = now;
			}

			/*
			 * Feed the pedometer and sleep tracker off the same
			 * magnitude read used for the motion timeout above --
			 * no extra I2C traffic for either.
			 *
			 * imu_ready, not just mg >= 0. A part that was never
			 * configured answers reads perfectly well and returns
			 * zeros (the failure the comment above describes), and
			 * zeros are not a failed read: they are a magnitude of
			 * 0 mg, a full 1 g away from rest. That would refresh
			 * last_step_motion on every pass -- pinning the ring to
			 * the fast poll for as long as it ran -- and make every
			 * sleep bucket look active, so a session could never
			 * start. Feeding nothing is the honest answer when
			 * there is no working accelerometer; sleep.c's gap
			 * handling closes any session that was open.
			 */
			if (imu_ready && mg >= 0) {
				if (abs(mg - 1000) > STEP_MOTION_MG) {
					last_step_motion = now;
				}
				steps_update(mg, now);
				sleep_feed(mg, now);
				note_motion(mg, now);
			}

			if (ble_imu_streaming()) {
				struct imu_accel a;

				if (imu_read_accel(&a) == 0) {
					ble_publish_imu(a.x, a.y, a.z);
				}
			}

			if (imu_take_wake_event()) {
				imu_clear_int();
				last_motion = now;
				next_window = now;	/* go look for a finger */
				LOG_INF("motion wake");
			}

			bool forced = atomic_cas(&force_measure, 1, 0);
			/*
			 * A continuous test build is never stale: its window
			 * only reaches IDLE if the PPG failed, and next_window
			 * still spaces those retries a period apart.
			 */
			bool stale = !HR_CONTINUOUS &&
				     (now - last_motion) > STILL_TIMEOUT_MS;
			/*
			 * An on-demand build never schedules: only `forced`
			 * below -- PPG streaming or measure-now -- opens a
			 * window.
			 */
			bool scheduled = !PPG_ON_DEMAND &&
					 (now >= next_window) && !stale;

			/*
			 * The one thing that opens a window while the ring is
			 * still. `stale` is deliberately not consulted: a
			 * sleeping hand is still by definition, so gating this
			 * on motion would only ever check the sessions that did
			 * not need checking. See "Sleep wear checks" above.
			 */
			bool wear_due = WEAR_CHECK_ENABLED &&
				sleep_wear_check_due(now,
						     WEAR_CHECK_INTERVAL_MS);

			/*
			 * A wear check yields to any other reason to be
			 * measuring. A forced or scheduled window is longer,
			 * already answers the same question at its close, and
			 * has a caller waiting on it -- so a wear check only
			 * shapes the window when it is the sole reason for
			 * opening one.
			 */
			/*
			 * A workout opens a window whenever one is due,
			 * stale or not: the wearer said they are exercising,
			 * which outranks the motion heuristic.
			 */
			bool workout_due = calories_workout_active() &&
					   now >= next_window;

			/*
			 * A spot reading takes the place of a scheduled window
			 * that falls due at the same moment -- it is the same
			 * green window, only longer -- but never of one the app
			 * asked for, or of a workout window. On-demand builds
			 * take none.
			 */
			struct spot_inputs spot_in = {
				.now_ms = now,
				.asleep = sleep_is_asleep(),
				.worn = worn_verdict,
				.still_ms = now - last_step_motion,
				.blocked = shipping || PPG_ON_DEMAND ||
					   calories_workout_active(),
			};
			enum spot_kind spot = spot_due(&spot_in);
			bool spot_only = spot != SPOT_NONE && !forced &&
					 !workout_due;

			bool wear_only = wear_due && !forced && !scheduled &&
					 !workout_due && spot == SPOT_NONE;

			/* Nothing lights up once ship mode is armed and the ring
			 * is only waiting for its charger to be unplugged.
			 */
			if (!shipping &&
			    (forced || scheduled || wear_due || workout_due ||
			     spot_only)) {
				if (ppg_on(wear_only || spot_only ||
					   calories_workout_active()) == 0) {
					state = RING_MEASURING;
					window_started = now;
					last_finger_seen = now;
					wear_check_window = wear_only;
					waiting_for_finger = !forced && !wear_only;
					skin_temp_step = 0;
					skin_temp_polls = 0;
					/* Each window gets its own budget of
					 * accelerometer retries.
					 */
					act_fail_count = 0;
					if (spot_only) {
						spot_begin(spot, now);
						hrv_session_begin(&spot_hrv);
					}
					LOG_INF("state -> %s%s", state_name[state],
						forced ? " (app requested)"
						: spot_only ? " (spot reading)"
						: wear_only ? " (sleep wear check)"
						: "");
					publish_all();
				} else {
					next_window = now + measure_period_ms;
					if (spot_only) {
						spot_not_started(spot, now);
					}

					/*
					 * Restart the interval so a PPG that
					 * cannot be brought up is retried once
					 * per interval instead of on every pass
					 * through this loop -- each attempt is a
					 * boost enable and, on a stalled bus, up
					 * to a 4 s probe. Records no verdict:
					 * "could not look" is not "saw nothing".
					 */
					if (wear_due) {
						sleep_note_wear_unavailable(now);
					}
				}
			} else {
				/*
				 * Poll fast enough to actually see footfalls
				 * while the ring is moving, and fall back to
				 * the idle rate once it is still. See
				 * STEP_POLL_MS.
				 */
				bool maybe_walking =
					(now - last_step_motion) < STEP_POLL_HOLD_MS;

				k_msleep(ble_imu_streaming() ? 20
					 : ble_gsr_streaming() ? GSR_STREAM_POLL_MS
					 : maybe_walking ? STEP_POLL_MS
					 : IDLE_POLL_MS);
			}
			break;
		}

		case RING_MEASURING: {
			int count = maxm86161_fifo_read(&ppg, samples,
							ARRAY_SIZE(samples));

			if (count > 0) {
				ppg_fail_count = 0;
				ble_publish_ppg(samples, (uint8_t)count);
				for (int i = 0; i < count; i++) {
					report(samples[i]);
				}
			} else if (count < 0) {
				LOG_ERR("FIFO read failed (%d)", count);

				/*
				 * Logging this forever was the whole bug. Give up
				 * after PPG_FAIL_LIMIT in a row, mark the part
				 * absent and fall back to idle so the next window
				 * re-probes it -- and so the status flag stops
				 * claiming a sensor that has not answered in a
				 * tenth of a second is healthy.
				 */
				if (ppg_fail_count < PPG_FAIL_LIMIT &&
				    ++ppg_fail_count == PPG_FAIL_LIMIT) {
					LOG_WRN("PPG unresponsive after %d reads -- "
						"marking absent, will re-probe next "
						"window", PPG_FAIL_LIMIT);
					ppg_off();
					ppg_present = false;
					subsystem_flags &= ~RING_FLAG_PPG_OK;
					state = RING_IDLE;
					next_window = now + measure_period_ms;
					/* The window died before it could say
					 * anything about wear. No-op unless a
					 * sleep session is open.
					 */
					sleep_note_wear_unavailable(now);
					publish_all();
					break;
				}
			}

			if (ble_imu_streaming()) {
				struct imu_accel a;

				if (imu_read_accel(&a) == 0) {
					ble_publish_imu(a.x, a.y, a.z);
				}
			}

			/*
			 * Keep the pedometer and sleep tracker fed during a
			 * measurement window too, not just while idle -- a
			 * window covers up to 15 s in every 60, and skipping
			 * it would silently undercount steps taken while
			 * worn and moving. Gated on imu_ready so a part
			 * already known dead is not charged a full I2C
			 * timeout here as well as in RING_IDLE.
			 *
			 * The IMU health machinery deliberately lives in
			 * RING_IDLE and is not duplicated here, so this read
			 * has no fail counter behind it to stop it retrying.
			 * Without a limit, an IMU that wedges while the PPG
			 * stays healthy would cost a full I2C timeout on
			 * every 20 ms pass for the whole window -- roughly
			 * 500 ms of stalled bus per pass, for 15 s of
			 * window, achieving nothing. Give up on the feed for
			 * the rest of this window instead; the next window
			 * starts fresh, and RING_IDLE still owns deciding
			 * whether the part is actually dead.
			 */
			if (imu_ready && act_fail_count < ACT_FAIL_LIMIT) {
				int act_mg = imu_magnitude_mg();

				if (act_mg >= 0) {
					act_fail_count = 0;
					if (abs(act_mg - 1000) > STEP_MOTION_MG) {
						/*
						 * Keeps the fast idle poll from
						 * being re-earned from scratch
						 * when the window closes: the
						 * hold would otherwise have
						 * expired mid-window and the
						 * first idle pass would use the
						 * slow rate that counts nothing.
						 */
						last_step_motion = now;
					}
					steps_update(act_mg, now);
					sleep_feed(act_mg, now);
					note_motion(act_mg, now);
				} else {
					/* Bounded by the enclosing condition. */
					act_fail_count++;
				}
			}

			/*
			 * Sensor-face temperature, once per window. Only on a
			 * pass whose FIFO read worked: see the blocking audit.
			 */
			if (count > 0 && skin_temp_step == 0 &&
			    (now - window_started) >= SKIN_TEMP_AT_MS) {
				skin_temp_step =
					maxm86161_temp_start(&ppg) == 0 ? 1 : 2;
			} else if (count > 0 && skin_temp_step == 1) {
				int16_t c100;
				int rc = maxm86161_temp_read(&ppg, &c100);

				/*
				 * A conversion takes about a millisecond, so
				 * one poll a pass normally finds it done.
				 * A part reset or shut down mid-conversion
				 * may never clear TEMP_EN; give up rather
				 * than read it every pass for the rest of
				 * the window.
				 */
				if (rc != -EBUSY ||
				    ++skin_temp_polls >= SKIN_TEMP_MAX_POLLS) {
					skin_temp_step = 2;
				}
				/*
				 * 15-45 C: a part reset mid-conversion (a PPG
				 * tune restarts it) reads back 0.00 C.
				 */
				if (rc == 0 && c100 > 1500 && c100 < 4500 &&
				    (spo2_window ? spo2_finger_present()
						 : hr_finger_present(&hr_state))) {
					skin_c100 = c100;
					if (epoch_skin_count < UINT16_MAX) {
						epoch_skin_sum += c100;
						epoch_skin_count++;
					}
				}
			}

			if (spo2_window ? spo2_finger_present()
					: hr_finger_present(&hr_state)) {
				waiting_for_finger = false;
				last_finger_seen = now;
				epoch_flags |= HIST_FLAG_WORN;

				/*
				 * A wear check must NOT refresh last_motion,
				 * and this is the whole reason wear_check_window
				 * exists.
				 *
				 * last_motion is what STILL_TIMEOUT_MS measures,
				 * so touching it here would clear `stale` -- and
				 * a ring that is genuinely worn passes this test
				 * on every wear check. The night would then look
				 * like continuous motion to the power model, the
				 * ordinary 15 s-in-60 duty cycle would resume,
				 * and confirming that the ring is worn would cost
				 * two orders of magnitude more LED time than the
				 * check itself. The wearer is asleep; their hand
				 * has not moved. Finding skin in front of the
				 * sensor is not evidence that it did.
				 *
				 * Any other window keeps the old behaviour: a
				 * finger found during a scheduled or app-forced
				 * window really does mean the ring is in use.
				 */
				if (!wear_check_window) {
					last_motion = now;
				}
			}

			/*
			 * A wear check runs only as long as the DC tracker needs
			 * to settle; it is not trying to find a heart rate. A
			 * spot reading runs its own length, or until motion has
			 * already spoilt it.
			 */
			uint32_t window_len = wear_check_window
					    ? WEAR_CHECK_WINDOW_MS
					    : spot_active() != SPOT_NONE
					    ? spot_window_ms()
					    : measure_window_ms;

			bool give_up = waiting_for_finger &&
				(now - window_started) > NO_FINGER_TIMEOUT_MS;
			bool done = (now - window_started) >= window_len ||
				    spot_should_stop();

			/*
			 * A workout window runs until the workout ends, unless
			 * the ring has plainly come off: see
			 * WORKOUT_NO_FINGER_MS. give_up still applies, so a
			 * window that never finds a finger closes at 6 s as
			 * usual.
			 */
			if (calories_workout_active() && !wear_check_window) {
				/*
				 * An SpO2 window that was already open when the
				 * workout started closes at once: it would
				 * otherwise run red/IR for the whole workout
				 * and never produce a heart rate. force_measure,
				 * set by the start request, reopens it in green
				 * on the next pass through RING_IDLE.
				 */
				done = spo2_window ||
				       (now - last_finger_seen) >
				       WORKOUT_NO_FINGER_MS;
			}

			/*
			 * Keep measuring as long as the app wants raw data, or
			 * for good in a continuous test build -- except a wear
			 * check, which has its own short length.
			 */
			if (ble_ppg_streaming() ||
			    (HR_CONTINUOUS && !wear_check_window)) {
				done = false;
				give_up = false;
			}

			if (done || give_up) {
				/*
				 * Every window answers the wear question on its
				 * way out, not just the ones opened to ask it --
				 * a scheduled or app-forced window that happens
				 * to land inside a sleep session has the reading
				 * already and it costs nothing to keep. Read
				 * before ppg_off() so it is plainly the value the
				 * window produced.
				 *
				 * Judged once, at the close, never latched from
				 * a sample partway through: hr_update() primes
				 * its DC tracker to the very first raw sample, so
				 * a startup transient can read as a finger for a
				 * moment. By the end of the window the tracker
				 * has settled and the reading means something.
				 *
				 * hr_primed() is the difference between "the
				 * sensor was empty" and "the sensor never
				 * reported". A window whose FIFO comes back
				 * empty for its whole length leaves hr_state
				 * untouched, and an empty read is not a failed
				 * one, so it never trips PPG_FAIL_LIMIT either:
				 * without this it would be recorded as a
				 * confident "not worn" produced by no data at
				 * all.
				 *
				 * Both calls no-op unless a sleep session is
				 * open, so nothing here disturbs ordinary use.
				 */
				bool settled = (now - window_started) >=
					       WEAR_SETTLE_MS;

				if (settled && hr_primed(&hr_state)) {
					worn_verdict =
						hr_finger_present(&hr_state);
					sleep_note_wear(worn_verdict, now);
				} else {
					sleep_note_wear_unavailable(now);
				}

				finish_spot(now, true);
				ppg_off();
				state = RING_IDLE;
				next_window = now + measure_period_ms;
				LOG_INF("state -> %s%s", state_name[state],
					give_up ? " (no finger)"
					: wear_check_window ? " (wear check done)"
					: "");
				publish_all();
			} else {
				k_msleep(POLL_INTERVAL_MS);
			}
			break;
		}
		}
	}

	return 0;
}
