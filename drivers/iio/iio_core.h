/* SPDX-License-Identifier: GPL-2.0-only */
/* The industrial I/O core function defs.
 *
 * Copyright (c) 2008 Jonathan Cameron
 *
 * These definitions are meant for use only within the IIO core, not individual
 * drivers.
 */

#ifndef _IIO_CORE_H_
#define _IIO_CORE_H_
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/iio/sysfs.h>

struct iio_buffer;
struct iio_chan_spec;
struct iio_dev;

#if defined(CONFIG_DEBUG_FS)
void iio_debugfs_create(void);
void iio_debugfs_remove(void);

void iio_device_unregister_debugfs(struct iio_dev *indio_dev);
void iio_device_register_debugfs(struct iio_dev *indio_dev);
#else
static inline void iio_debugfs_create(void) {}
static inline void iio_debugfs_remove(void) {}

static inline void iio_device_register_debugfs(struct iio_dev *indio_dev) {}
static inline void iio_device_unregister_debugfs(struct iio_dev *indio_dev) {}
#endif /* CONFIG_DEBUG_FS */

extern const struct device_type iio_device_type;

struct iio_dev_buffer_pair {
	struct iio_dev		*indio_dev;
	struct iio_buffer	*buffer;
};

#define IIO_IOCTL_UNHANDLED	1
struct iio_ioctl_handler {
	struct list_head entry;
	long (*ioctl)(struct iio_dev *indio_dev, struct file *filp,
		      unsigned int cmd, unsigned long arg);
};

void iio_device_ioctl_handler_register(struct iio_dev *indio_dev,
				       struct iio_ioctl_handler *h);
void iio_device_ioctl_handler_unregister(struct iio_ioctl_handler *h);

ssize_t do_iio_read_channel_label(struct iio_dev *indio_dev,
				  const struct iio_chan_spec *c,
				  char *buf);

typedef typeof_member(struct device_attribute, show) iio_attr_show_t;
typedef typeof_member(struct device_attribute, store) iio_attr_store_t;

/**
 * struct iio_chan_attr - IIO core managed channel attribute
 * @iio_attr:	underlying IIO device attribute
 * @c:		specification for the underlying channel (if any)
 * @l:		list head for maintaining list of dynamically created attrs
 *
 * Other IIO core attribute types extend this one and must embed it as their
 * first member, since attribute lists are freed through this type.
 */
struct iio_chan_attr {
	struct iio_dev_attr iio_attr;
	const struct iio_chan_spec *c;
	struct list_head l;
};

#define to_iio_chan_attr(_dev_attr)					\
	container_of(to_iio_dev_attr(_dev_attr), struct iio_chan_attr, iio_attr)

/**
 * struct iio_chan_attr_ctx - context for creating an IIO channel attribute
 * @chan:	specification for the underlying channel
 * @attr_list:	list the attribute is added to
 * @name:	full attribute name
 */
struct iio_chan_attr_ctx {
	const struct iio_chan_spec *chan;
	struct list_head *attr_list;
	char name[NAME_MAX + 1];
};

int iio_chan_attr_prepare(struct iio_chan_attr_ctx *ctx, struct device *dev,
			  const struct iio_chan_spec *chan,
			  enum iio_shared_by shared_by, const char *postfix,
			  struct list_head *attr_list);
int iio_chan_attr_add(const struct iio_chan_attr_ctx *ctx,
		      struct iio_chan_attr *attr,
		      iio_attr_show_t readfunc, iio_attr_store_t writefunc,
		      u64 mask);
void iio_free_chan_devattr_list(struct list_head *attr_list);

int iio_device_register_sysfs_group(struct iio_dev *indio_dev,
				    const struct attribute_group *group);

ssize_t iio_format_value(char *buf, unsigned int type, int size, int *vals);

/* Event interface flags */
#define IIO_BUSY_BIT_POS 1

#ifdef CONFIG_IIO_BUFFER
struct poll_table_struct;

__poll_t iio_buffer_poll_wrapper(struct file *filp,
				 struct poll_table_struct *wait);
ssize_t iio_buffer_read_wrapper(struct file *filp, char __user *buf,
				size_t n, loff_t *f_ps);
ssize_t iio_buffer_write_wrapper(struct file *filp, const char __user *buf,
				 size_t n, loff_t *f_ps);

int iio_buffers_alloc_sysfs_and_mask(struct iio_dev *indio_dev);
void iio_buffers_free_sysfs_and_mask(struct iio_dev *indio_dev);

#define iio_buffer_poll_addr (&iio_buffer_poll_wrapper)
#define iio_buffer_read_outer_addr (&iio_buffer_read_wrapper)
#define iio_buffer_write_outer_addr (&iio_buffer_write_wrapper)

void iio_disable_all_buffers(struct iio_dev *indio_dev);
void iio_buffer_wakeup_poll(struct iio_dev *indio_dev);
void iio_device_detach_buffers(struct iio_dev *indio_dev);

#else

#define iio_buffer_poll_addr NULL
#define iio_buffer_read_outer_addr NULL
#define iio_buffer_write_outer_addr NULL

static inline int iio_buffers_alloc_sysfs_and_mask(struct iio_dev *indio_dev)
{
	return 0;
}

static inline void iio_buffers_free_sysfs_and_mask(struct iio_dev *indio_dev) {}

static inline void iio_disable_all_buffers(struct iio_dev *indio_dev) {}
static inline void iio_buffer_wakeup_poll(struct iio_dev *indio_dev) {}
static inline void iio_device_detach_buffers(struct iio_dev *indio_dev) {}

#endif

int iio_device_register_eventset(struct iio_dev *indio_dev);
void iio_device_unregister_eventset(struct iio_dev *indio_dev);
void iio_device_wakeup_eventset(struct iio_dev *indio_dev);

struct iio_event_interface;
bool iio_event_enabled(const struct iio_event_interface *ev_int);

#if IS_ENABLED(CONFIG_KUNIT)
ssize_t __iio_chan_prefix_emit(struct device *dev,
			       const struct iio_chan_spec *chan,
			       enum iio_shared_by shared_by,
			       char *buf, size_t len);
ssize_t iio_write_channel_info(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t len);
#endif

#endif
