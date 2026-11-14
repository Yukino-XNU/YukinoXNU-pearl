/* SPDX-License-Identifier: MIT */
#include <lk/pearl_sensors.h>

int pearl_sensor_slot(unsigned type)
{
    switch (type) {
    case 1: return 0;
    case 4: return 1;
    case 2: return 2;
    case 5: return 3;
    case 71: return 4; /* lsm6dso_temp: milli-degrees Celsius */
    default: return -1;
    }
}

int pearl_sensor_fixed(const struct pearl_sensor_metadata *m, const int raw[3], int fixed[3])
{
    if (!m || !m->gain || m->gain > 1000000 || !raw || !fixed || pearl_sensor_slot(m->type) < 0)
        return -1;
    if (m->type == 71) {
        __INT64_TYPE__ value = (__INT64_TYPE__)raw[0] * 65536 / m->gain;
        if (value > 2147483647LL) value = 2147483647LL;
        if (value < -2147483647LL) value = -2147483647LL;
        fixed[0] = (int)value;
        fixed[1] = fixed[2] = 0;
        return 0;
    }
    for (unsigned i = 0; i < 3; ++i) {
        __INT64_TYPE__ value = (__INT64_TYPE__)raw[i] * 65536;
        if (m->type == 1) {
            /* Android proper acceleration is m/s²; CoreMotion gravity
             * acceleration is expressed in g with the opposite sign. */
            __INT64_TYPE__ denominator = (__INT64_TYPE__)m->gain * 980665;
            value = -((value / denominator) * 100000 + (value % denominator) * 100000 / denominator);
        } else value /= m->gain;
        if (value > 2147483647LL) value = 2147483647LL;
        if (value < -2147483647LL) value = -2147483647LL; /* 0x80000000 is IOFixed NaN */
        fixed[i] = (int)value;
    }
    return 0;
}

int pearl_sensor_time_ns(struct pearl_sensor_clock *clock, lk_u64 remote_ns,
                         lk_u64 received_ns, lk_u64 *host_ns)
{
    if (!clock || !remote_ns || !received_ns || !host_ns) return -1;
    if (!clock->initialized) {
        clock->remote_ns = remote_ns;
        clock->host_ns = received_ns;
        clock->initialized = 1;
    }
    if (remote_ns >= clock->remote_ns) {
        lk_u64 delta = remote_ns - clock->remote_ns;
        if (delta > ~(lk_u64)0 - clock->host_ns) return -1;
        *host_ns = clock->host_ns + delta;
    } else {
        lk_u64 delta = clock->remote_ns - remote_ns;
        if (delta >= clock->host_ns) return -1;
        *host_ns = clock->host_ns - delta;
    }
    return 0;
}
