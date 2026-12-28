// SPDX-License-Identifier: GPL-2.0
#include <linux/tty.h>
#include "tty.h"

/* Legacy tty mutex glue */

/**
 * tty_lock_ref - lock a tty and take a reference to it
 * @tty: tty to lock
 *
 * Takes a reference to @tty and locks it. To be used only where nothing else
 * guarantees @tty stays alive while locked. I.e. by the open and release
 * paths and by the tty hangup. Everyone else should use tty_lock().
 *
 * Paired with tty_unlock_ref().
 */
void tty_lock_ref(struct tty_struct *tty)
{
	tty_kref_get(tty);
	tty_lock(tty);
}

/**
 * tty_unlock_ref - unlock a tty and drop a reference to it
 * @tty: tty to unlock
 *
 * Counterpart of tty_lock_ref(). Also used to unlock ttys returned locked from
 * tty_init_dev().
 */
void tty_unlock_ref(struct tty_struct *tty)
{
	tty_unlock(tty);
	tty_kref_put(tty);
}

void tty_lock_slave(struct tty_struct *tty)
{
	if (tty && tty != tty->link)
		tty_lock_ref(tty);
}

void tty_unlock_slave(struct tty_struct *tty)
{
	if (tty && tty != tty->link)
		tty_unlock_ref(tty);
}

void tty_set_lock_subclass(struct tty_struct *tty)
{
	lockdep_set_subclass(&tty->legacy_mutex, TTY_LOCK_SLAVE);
}
