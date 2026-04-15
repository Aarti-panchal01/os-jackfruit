#ifndef MONITOR_IOCTL_H
#define MONITOR_IOCTL_H

#include <linux/ioctl.h>

#define MONITOR_MAGIC 'M'

/* Register a container PID with soft/hard memory limits (in bytes) */
struct container_reg {
    pid_t   pid;
    long    soft_limit;   /* bytes — warn when RSS exceeds this */
    long    hard_limit;   /* bytes — kill when RSS exceeds this */
    char    name[64];     /* human-readable container name      */
};

/* Unregister a container by PID */
struct container_unreg {
    pid_t pid;
};

/* Query current RSS for a PID (kernel fills rss_bytes on return) */
struct container_query {
    pid_t pid;
    long  rss_bytes;
};

#define MONITOR_REGISTER   _IOW(MONITOR_MAGIC, 1, struct container_reg)
#define MONITOR_UNREGISTER _IOW(MONITOR_MAGIC, 2, struct container_unreg)
#define MONITOR_QUERY      _IOWR(MONITOR_MAGIC, 3, struct container_query)

#define MONITOR_DEVICE "/dev/container_monitor"

#endif /* MONITOR_IOCTL_H */
