/* The console's power state, read from the SceSystemStateMgrInfo event flag,
 * whose low 16 bits follow Orbis SystemState: 1000=WORKING,
 * 500=MAIN_ON_STANDBY (entered first on Rest Mode), 300=SUSPEND_ON_GOING
 * (final suspend barrier into S3/solid orange). */
#ifndef PH_PS4_POWER_H
#define PH_PS4_POWER_H

enum { POWER_UNKNOWN, POWER_WORKING, POWER_GOING_TO_REST, POWER_IN_REST };

int  power_state(void);
int  power_state_raw(unsigned *raw_bits);
void power_close(void);

#endif
