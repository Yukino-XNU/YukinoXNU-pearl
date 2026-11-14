/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>

#define PEARL_SENSOR_COUNT 5U
struct pearl_sensor_metadata {
    lk_u32 type, gain;
    char name[17], vendor[17];
};
struct pearl_sensor_sample {
    lk_u32 type, accuracy;
    lk_u64 timestamp_ns;
    int raw[3];
};
/* One mapping for the whole SCP, including samples delivered out of sensor
 * order. Both bases are nanoseconds; callers serialize access to this state. */
struct pearl_sensor_clock {
    lk_u64 remote_ns, host_ns;
    lk_u32 initialized;
};
/* IOHID uses 16.16 physical values. accel is in g, gyro radians/second,
 * compass microtesla; the light event is an integer lux value. */
#ifdef __cplusplus
extern "C" {
#endif
int pearl_sensor_fixed(const struct pearl_sensor_metadata *, const int raw[3], int fixed[3]);
int pearl_sensor_time_ns(struct pearl_sensor_clock *, lk_u64 remote_ns,
                         lk_u64 received_ns, lk_u64 *host_ns);
int pearl_sensor_slot(unsigned type);
int pearl_sensor_publish(const struct pearl_sensor_metadata *);
void pearl_sensor_dispatch(const struct pearl_sensor_sample *);
/* Asynchronous requests; only the SCP worker touches the mailbox. */
void pearl_scp_sensor_request(unsigned type, unsigned interval_us, int enabled);
#ifdef __cplusplus
}
#endif
