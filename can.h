#ifndef DEBUG_BOX_CAN_H
#define DEBUG_BOX_CAN_H

#include <poll.h>
#include <stdio.h>

#define CAN_CHANNEL_COUNT 2

void can_init(int demo);
void can_pollfds(struct pollfd *fds);
void can_receive(const struct pollfd *fds);
int can_periodic_timeout(void);
void can_status(FILE *out, unsigned long long since, unsigned limit, int forward);
const char *can_action(const char *action, char *body);

#endif
