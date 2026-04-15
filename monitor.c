/*
 * monitor.c — Kernel-space memory monitor LKM
 *
 * Tracks container PIDs, checks RSS periodically, enforces
 * soft (warn) and hard (kill) memory limits via /dev/container_monitor.
 *
 * Build: make -C /lib/modules/$(uname -r)/build M=$(pwd) modules
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/signal.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include "monitor_ioctl.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Aarti Panchal PES2UG24AM005");
MODULE_DESCRIPTION("Container memory monitor LKM");
MODULE_VERSION("1.0");

#define DEVICE_NAME "container_monitor"
#define CLASS_NAME  "cmonitor"
#define CHECK_INTERVAL_MS 2000   /* poll every 2 seconds */

/* ------------------------------------------------------------------ */
/* Per-container tracking entry                                         */
/* ------------------------------------------------------------------ */
struct container_entry {
    struct list_head list;
    pid_t   pid;
    long    soft_limit;          /* bytes */
    long    hard_limit;          /* bytes */
    char    name[64];
    int     soft_warned;         /* have we already warned once? */
};

static LIST_HEAD(container_list);
static DEFINE_MUTEX(list_mutex);

/* ------------------------------------------------------------------ */
/* Character device bookkeeping                                         */
/* ------------------------------------------------------------------ */
static dev_t         dev_num;
static struct cdev   c_dev;
static struct class *dev_class;

/* ------------------------------------------------------------------ */
/* Timer for periodic RSS checks                                        */
/* ------------------------------------------------------------------ */
static struct timer_list check_timer;

/* ------------------------------------------------------------------ */
/* Helper: get RSS in bytes for a pid                                   */
/* ------------------------------------------------------------------ */
static long get_rss_bytes(pid_t pid)
{
    struct task_struct *task;
    long rss = -1;

    rcu_read_lock();
    task = pid_task(find_vpid(pid), PIDTYPE_PID);
    if (task && task->mm)
        rss = (long)get_mm_rss(task->mm) << PAGE_SHIFT;
    rcu_read_unlock();

    return rss;
}

/* ------------------------------------------------------------------ */
/* Timer callback — check all registered containers                    */
/* ------------------------------------------------------------------ */
static void check_memory(struct timer_list *t)
{
    struct container_entry *entry, *tmp;
    long rss;

    mutex_lock(&list_mutex);
    list_for_each_entry_safe(entry, tmp, &container_list, list) {
        rss = get_rss_bytes(entry->pid);

        if (rss < 0) {
            /* Process no longer exists — remove stale entry */
            pr_info("container_monitor: [%s pid=%d] process gone, removing\n",
                    entry->name, entry->pid);
            list_del(&entry->list);
            kfree(entry);
            continue;
        }

        if (entry->hard_limit > 0 && rss > entry->hard_limit) {
            pr_warn("container_monitor: [%s pid=%d] HARD LIMIT exceeded "
                    "rss=%ldMiB limit=%ldMiB — sending SIGKILL\n",
                    entry->name, entry->pid,
                    rss >> 20, entry->hard_limit >> 20);
            kill_pid(find_vpid(entry->pid), SIGKILL, 1);
        } else if (entry->soft_limit > 0 && rss > entry->soft_limit
                   && !entry->soft_warned) {
            pr_warn("container_monitor: [%s pid=%d] SOFT LIMIT exceeded "
                    "rss=%ldMiB limit=%ldMiB — warning\n",
                    entry->name, entry->pid,
                    rss >> 20, entry->soft_limit >> 20);
            entry->soft_warned = 1;
        }
    }
    mutex_unlock(&list_mutex);

    /* Re-arm the timer */
    mod_timer(&check_timer, jiffies + msecs_to_jiffies(CHECK_INTERVAL_MS));
}

/* ------------------------------------------------------------------ */
/* ioctl handler                                                        */
/* ------------------------------------------------------------------ */
static long monitor_ioctl(struct file *file, unsigned int cmd,
                           unsigned long arg)
{
    struct container_entry *entry, *tmp;
    struct container_reg    reg;
    struct container_unreg  unreg;
    struct container_query  query;
    int found;

    switch (cmd) {

    case MONITOR_REGISTER:
        if (copy_from_user(&reg, (void __user *)arg, sizeof(reg)))
            return -EFAULT;

        entry = kmalloc(sizeof(*entry), GFP_KERNEL);
        if (!entry)
            return -ENOMEM;

        entry->pid        = reg.pid;
        entry->soft_limit = reg.soft_limit;
        entry->hard_limit = reg.hard_limit;
        entry->soft_warned = 0;
        strncpy(entry->name, reg.name, sizeof(entry->name) - 1);
        entry->name[sizeof(entry->name) - 1] = '\0';
        INIT_LIST_HEAD(&entry->list);

        mutex_lock(&list_mutex);
        list_add_tail(&entry->list, &container_list);
        mutex_unlock(&list_mutex);

        pr_info("container_monitor: registered [%s pid=%d] "
                "soft=%ldMiB hard=%ldMiB\n",
                entry->name, entry->pid,
                entry->soft_limit >> 20, entry->hard_limit >> 20);
        return 0;

    case MONITOR_UNREGISTER:
        if (copy_from_user(&unreg, (void __user *)arg, sizeof(unreg)))
            return -EFAULT;

        found = 0;
        mutex_lock(&list_mutex);
        list_for_each_entry_safe(entry, tmp, &container_list, list) {
            if (entry->pid == unreg.pid) {
                list_del(&entry->list);
                kfree(entry);
                found = 1;
                break;
            }
        }
        mutex_unlock(&list_mutex);

        if (!found)
            return -ESRCH;

        pr_info("container_monitor: unregistered pid=%d\n", unreg.pid);
        return 0;

    case MONITOR_QUERY:
        if (copy_from_user(&query, (void __user *)arg, sizeof(query)))
            return -EFAULT;

        query.rss_bytes = get_rss_bytes(query.pid);

        if (copy_to_user((void __user *)arg, &query, sizeof(query)))
            return -EFAULT;
        return 0;

    default:
        return -ENOTTY;
    }
}

/* ------------------------------------------------------------------ */
/* File operations                                                      */
/* ------------------------------------------------------------------ */
static int     monitor_open(struct inode *i, struct file *f) { return 0; }
static int     monitor_release(struct inode *i, struct file *f) { return 0; }

static const struct file_operations fops = {
    .owner          = THIS_MODULE,
    .open           = monitor_open,
    .release        = monitor_release,
    .unlocked_ioctl = monitor_ioctl,
};

/* ------------------------------------------------------------------ */
/* Module init / exit                                                   */
/* ------------------------------------------------------------------ */
static int __init monitor_init(void)
{
    int ret;
    struct device *dev;

    ret = alloc_chrdev_region(&dev_num, 0, 1, DEVICE_NAME);
    if (ret < 0) {
        pr_err("container_monitor: alloc_chrdev_region failed: %d\n", ret);
        return ret;
    }

    cdev_init(&c_dev, &fops);
    ret = cdev_add(&c_dev, dev_num, 1);
    if (ret < 0) {
        pr_err("container_monitor: cdev_add failed: %d\n", ret);
        goto err_chrdev;
    }

    dev_class = class_create(THIS_MODULE, CLASS_NAME);
    if (IS_ERR(dev_class)) {
        ret = PTR_ERR(dev_class);
        pr_err("container_monitor: class_create failed: %d\n", ret);
        goto err_cdev;
    }

    dev = device_create(dev_class, NULL, dev_num, NULL, DEVICE_NAME);
    if (IS_ERR(dev)) {
        ret = PTR_ERR(dev);
        pr_err("container_monitor: device_create failed: %d\n", ret);
        goto err_class;
    }

    timer_setup(&check_timer, check_memory, 0);
    mod_timer(&check_timer, jiffies + msecs_to_jiffies(CHECK_INTERVAL_MS));

    pr_info("container_monitor: loaded, device /dev/%s\n", DEVICE_NAME);
    return 0;

err_class:
    class_destroy(dev_class);
err_cdev:
    cdev_del(&c_dev);
err_chrdev:
    unregister_chrdev_region(dev_num, 1);
    return ret;
}

static void __exit monitor_exit(void)
{
    struct container_entry *entry, *tmp;

    del_timer_sync(&check_timer);

    mutex_lock(&list_mutex);
    list_for_each_entry_safe(entry, tmp, &container_list, list) {
        list_del(&entry->list);
        kfree(entry);
    }
    mutex_unlock(&list_mutex);

    device_destroy(dev_class, dev_num);
    class_destroy(dev_class);
    cdev_del(&c_dev);
    unregister_chrdev_region(dev_num, 1);

    pr_info("container_monitor: unloaded\n");
}

module_init(monitor_init);
module_exit(monitor_exit);
