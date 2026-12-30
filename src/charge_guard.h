/*
 * Charge temperature cutoff, from the temperature sensors already on the
 * board.
 *
 * The PMIC's own battery thermistor input (TS, ball C3) is unconnected and
 * cannot be routed out on this flex, so firmware clears TS_EN and nothing
 * in hardware limits the charge temperature. This is the substitute: main.c
 * passes in the nRF die and PPG die temperatures on every PMIC poll, and
 * holds CD high (charge disabled) while the answer is no.
 *
 * WHAT IT IS NOT. Neither sensor is at the cell. A cell heating on its own
 * is seen late and attenuated, through the housing. The nRF die is
 * specified to +-5 C (Nordic's figure) and the MAXM86161 datasheet gives no
 * accuracy at all, so the default limits sit 5 C inside the usual 0-45 C
 * charging range. No cell datasheet is on file: check the limits against
 * it. The IMU's sensor is not used because its offset is +-15 C (LSM6DSV
 * datasheet, table 5).
 *
 * RULES. The hotter sensor decides "too hot", the colder one "too cold".
 * With no reading at all the answer is no. A trip is immediate; charging
 * resumes only once both limits are cleared by 3 C and at least a minute
 * has passed.
 */

#ifndef CHARGE_GUARD_H_
#define CHARGE_GUARD_H_

#include <stdbool.h>
#include <stdint.h>

/* "No reading" for either sensor. */
#define CHARGE_GUARD_NONE	INT16_MIN

#define CHARGE_GUARD_HYST_C100	300
#define CHARGE_GUARD_HOLD_MS	60000

void charge_guard_init(void);

/* Temperatures in 0.01 C. Returns true if charging is allowed. */
bool charge_guard_update(int16_t mcu_c100, int16_t ppg_c100, int64_t now_ms);

#endif /* CHARGE_GUARD_H_ */
