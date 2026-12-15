#pragma once
#include <stdint.h>

// Single producer: TCP parser. Never do I2C work in the receive path.
void imu_request(uint64_t hz, uint32_t epoch);
void imu_identity_changed(void);
