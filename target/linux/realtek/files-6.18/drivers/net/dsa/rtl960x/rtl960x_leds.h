/* SPDX-License-Identifier: GPL-2.0-only */
/* Switch LED-engine interface for the RTL960x family (RTL9607C) */

#ifndef __RTL960X_LEDS_H
#define __RTL960X_LEDS_H

#include "rtl960x_dsa.h"

int rtl960x_leds_setup(struct rtl960x_dsa *priv);
void rtl960x_leds_remove(struct rtl960x_dsa *priv);

#endif /* __RTL960X_LEDS_H */
