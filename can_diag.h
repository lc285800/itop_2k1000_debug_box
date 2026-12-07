#ifndef DEBUG_BOX_CAN_DIAG_H
#define DEBUG_BOX_CAN_DIAG_H

#include <linux/can/netlink.h>
#include <stdbool.h>
#include <stdint.h>

struct can_diagnostics {
    bool has_state;
    bool has_counters;
    bool has_stats;
    uint32_t state;
    struct can_berr_counter counters;
    struct can_device_stats stats;
};

void can_read_diagnostics(int ifindex, struct can_diagnostics *diagnostics);

#endif
