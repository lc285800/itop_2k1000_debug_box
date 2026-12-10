#ifndef DEBUG_BOX_NET_H
#define DEBUG_BOX_NET_H

#include <poll.h>
#include <stdio.h>

#define NET_POLL_COUNT 3

void net_init(int demo);
int net_timeout(void);
void net_pollfds(struct pollfd *fds);
void net_process(const struct pollfd *fds);
void net_status(FILE *out, unsigned long long since, unsigned limit);
const char *net_action(const char *action, char *body);

#endif
