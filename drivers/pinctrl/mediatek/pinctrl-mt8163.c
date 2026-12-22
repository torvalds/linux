// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Ben Grisdale <bengris32@protonmail.ch>
 */

#include "pinctrl-mtk-mt8163.h"
#include "pinctrl-paris.h"

#define PIN_FIELD15(_s_pin, _e_pin, _s_addr, _x_addrs, _s_bit, _x_bits)	\
	PIN_FIELD_CALC(_s_pin, _e_pin, 0, _s_addr, _x_addrs, _s_bit,	\
		       _x_bits, 15, 0)

#define PIN_FIELD16(_s_pin, _e_pin, _s_addr, _x_addrs, _s_bit, _x_bits)	\
	PIN_FIELD_CALC(_s_pin, _e_pin, 0, _s_addr, _x_addrs, _s_bit,	\
		       _x_bits, 16, 0)

#define PINS_FIELD16(_s_pin, _e_pin, _s_addr, _x_addrs, _s_bit, _x_bits)\
	PIN_FIELD_CALC(_s_pin, _e_pin, 0, _s_addr, _x_addrs, _s_bit,	\
		       _x_bits, 16, 1)

static const struct mtk_pin_field_calc mt8163_pin_mode_range[] = {
	PIN_FIELD15(0, 154, 0x600, 0x10, 0, 3),
};

static const struct mtk_pin_field_calc mt8163_pin_dir_range[] = {
	PIN_FIELD16(0, 154, 0x0, 0x10, 0, 1),
};

static const struct mtk_pin_field_calc mt8163_pin_di_range[] = {
	PIN_FIELD16(0, 154, 0x500, 0x10, 0, 1),
};

static const struct mtk_pin_field_calc mt8163_pin_do_range[] = {
	PIN_FIELD16(0, 154, 0x400, 0x10, 0, 1),
};

static const struct mtk_pin_field_calc mt8163_pin_sr_range[] = {
	PINS_FIELD16(0, 6, 0xb00, 0x10, 3, 1),		/* PWRAP_SPI0_MI - PWRAP_SPI0_CSN2 */
	PINS_FIELD16(7, 9, 0xb00, 0x10, 15, 1),		/* AUD_CLK_MOSI - AUD_DAT_MOSI */
	PINS_FIELD16(10, 13, 0xb00, 0x10, 11, 1),	/* RTC32K_CK - SRCLKENAI */
	PINS_FIELD16(14, 17, 0xb10, 0x10, 7, 1),	/* URXD2 - UTXD3 */
	PINS_FIELD16(18, 21, 0xb10, 0x10, 11, 1),	/* PCM_CLK - PCM_TX */
	PINS_FIELD16(22, 26, 0xb20, 0x10, 3, 1),	/* EINT0 - EINT4 */
	PINS_FIELD16(27, 32, 0xb20, 0x10, 7, 1),	/* EINT5 - EINT10 */
	PINS_FIELD16(33, 33, 0xb30, 0x10, 7, 1),	/* KPROW0 */
	PINS_FIELD16(34, 38, 0xb30, 0x10, 11, 1),	/* KPROW1 - KPCOL2 */
	PINS_FIELD16(39, 42, 0xb30, 0x10, 15, 1),	/* JTMS - JTDO */
	PINS_FIELD16(43, 45, 0xb40, 0x10, 15, 1),	/* EINT11 - EINT13 */
	PINS_FIELD16(46, 49, 0xb50, 0x10, 3, 1),	/* EINT14 - EINT17 */
	PINS_FIELD16(50, 52, 0xb70, 0x10, 3, 1),	/* EINT18 - EINT20 */
	PINS_FIELD16(53, 56, 0xb50, 0x10, 15, 1),	/* SPI_CS - SPI_MO */
	PINS_FIELD16(59, 59, 0xb40, 0x10, 7, 1),	/* DISP_PWM */
	PINS_FIELD16(60, 62, 0xb40, 0x10, 3, 1),	/* WB_RSTB - F2W_CLK */
	PINS_FIELD16(63, 65, 0xb40, 0x10, 7, 1),	/* WB_SCLK - WB_SEN */
	PINS_FIELD16(66, 71, 0xb40, 0x10, 11, 1),	/* WB_CRTL0 - WB_CRTL5 */
	PINS_FIELD16(72, 74, 0xb50, 0x10, 7, 1),	/* I2S_DATA_IN - I2S_BCK */
	PINS_FIELD16(79, 84, 0xb50, 0x10, 11, 1),	/* URXD0 - DSI_TE */
	PINS_FIELD16(85, 85, 0xce0, 0x10, 3, 1),	/* MSDC2_CMD */
	PINS_FIELD16(86, 86, 0xcd0, 0x10, 3, 1),	/* MSDC2_CLK */
	PINS_FIELD16(87, 90, 0xcf0, 0x10, 3, 1),	/* MSDC2_DAT0 - MSDC2_DAT3 */
	PINS_FIELD16(117, 120, 0xb60, 0x10, 15, 1),	/* CMDAT0 - CMPCLK */
	PINS_FIELD16(121, 121, 0xc80, 0x10, 3, 1),	/* MSDC1_CMD */
	PINS_FIELD16(122, 122, 0xc70, 0x10, 3, 1),	/* MSDC1_CLK */
	PINS_FIELD16(123, 126, 0xc90, 0x10, 3, 1),	/* MSDC1_DAT0 - MSDC1_DAT3 */
	PINS_FIELD16(127, 131, 0xc20, 0x10, 3, 1),	/* MSDC0_DAT7 - MSDC0_RSTB */
	PINS_FIELD16(132, 132, 0xc10, 0x10, 3, 1),	/* MSDC0_CMD */
	PINS_FIELD16(133, 133, 0xc00, 0x10, 3, 1),	/* MSDC0_CLK */
	PINS_FIELD16(134, 137, 0xc20, 0x10, 3, 1),	/* MSDC0_DAT3 - MSDC0_DAT0 */
	PINS_FIELD16(142, 142, 0xb50, 0x10, 3, 1),	/* EINT21 */
	PINS_FIELD16(143, 147, 0xf20, 0x10, 3, 1),	/* MSDC3_DAT7 - MSDC3_RSTB */
	PINS_FIELD16(148, 148, 0xf10, 0x10, 3, 1),	/* MSDC3_CMD */
	PINS_FIELD16(149, 149, 0xf00, 0x10, 3, 1),	/* MSDC3_CLK */
	PINS_FIELD16(150, 154, 0xf20, 0x10, 3, 1),	/* MSDC3_DAT3 - MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_smt_range[] = {
	PINS_FIELD16(0, 9, 0x920, 0x10, 0, 1),		/* PWRAP_SPI0_MI - AUD_DAT_MOSI */
	PINS_FIELD16(10, 13, 0x920, 0x10, 1, 1),	/* RTC32K_CK - SRCLKENAI */
	PINS_FIELD16(14, 28, 0x920, 0x10, 2, 1),	/* URXD2 - EINT6 */
	PINS_FIELD16(29, 32, 0x920, 0x10, 3, 1),	/* EINT7 - EINT10 */
	PINS_FIELD16(33, 33, 0x930, 0x10, 11, 1),	/* KPROW0 */
	PINS_FIELD16(34, 38, 0x920, 0x10, 10, 1),	/* KPROW1 - KPCOL2 */
	PINS_FIELD16(39, 42, 0x920, 0x10, 11, 1),	/* JTMS - JTDO */
	PINS_FIELD16(43, 45, 0x920, 0x10, 12, 1),	/* EINT11 - EINT13 */
	PINS_FIELD16(46, 49, 0x920, 0x10, 13, 1),	/* EINT14 - EINT17 */
	PINS_FIELD16(50, 52, 0x930, 0x10, 10, 1),	/* EINT18 - EINT20 */
	PINS_FIELD16(53, 56, 0x920, 0x10, 14, 1),	/* SPI_CS - SPI_MO */
	PINS_FIELD16(57, 58, 0x930, 0x10, 0, 1),	/* SDA1 - SCL1 */
	PINS_FIELD16(59, 65, 0x930, 0x10, 2, 1),	/* DISP_PWM - WB_SEN */
	PINS_FIELD16(66, 71, 0x930, 0x10, 3, 1),	/* WB_CRTL0 - WB_CRTL5 */
	PINS_FIELD16(72, 74, 0x930, 0x10, 4, 1),	/* I2S_DATA_IN - I2S_BCK */
	PINS_FIELD16(75, 76, 0x920, 0x10, 15, 1),	/* SDA0 - SCL0 */
	PINS_FIELD16(77, 78, 0x930, 0x10, 1, 1),	/* SDA2 - SCL2 */
	PINS_FIELD16(79, 82, 0x930, 0x10, 5, 1),	/* URXD0 - UTXD1 */
	PINS_FIELD16(83, 84, 0x930, 0x10, 6, 1),	/* LCM_RST - DSI_TE */
	PINS_FIELD16(85, 85, 0xce0, 0x10, 11, 1),	/* MSDC2_CMD */
	PINS_FIELD16(86, 86, 0xcd0, 0x10, 11, 1),	/* MSDC2_CLK */
	PINS_FIELD16(87, 87, 0xd00, 0x10, 3, 1),	/* MSDC2_DAT0 */
	PINS_FIELD16(88, 88, 0xd00, 0x10, 7, 1),	/* MSDC2_DAT1 */
	PINS_FIELD16(89, 89, 0xd00, 0x10, 11, 1),	/* MSDC2_DAT2 */
	PINS_FIELD16(90, 90, 0xd00, 0x10, 15, 1),	/* MSDC2_DAT3 */
	PINS_FIELD16(117, 120, 0x930, 0x10, 7, 1),	/* CMDAT0 - CMPCLK */
	PINS_FIELD16(121, 121, 0xc80, 0x10, 11, 1),	/* MSDC1_CMD */
	PINS_FIELD16(122, 122, 0xc70, 0x10, 11, 1),	/* MSDC1_CLK */
	PINS_FIELD16(123, 123, 0xca0, 0x10, 3, 1),	/* MSDC1_DAT0 */
	PINS_FIELD16(124, 124, 0xca0, 0x10, 7, 1),	/* MSDC1_DAT1 */
	PINS_FIELD16(125, 125, 0xca0, 0x10, 11, 1),	/* MSDC1_DAT2 */
	PINS_FIELD16(126, 126, 0xca0, 0x10, 15, 1),	/* MSDC1_DAT3 */
	PINS_FIELD16(127, 127, 0xc40, 0x10, 15, 1),	/* MSDC0_DAT7 */
	PINS_FIELD16(128, 128, 0xc40, 0x10, 11, 1),	/* MSDC0_DAT6 */
	PINS_FIELD16(129, 129, 0xc40, 0x10, 7, 1),	/* MSDC0_DAT5 */
	PINS_FIELD16(130, 130, 0xc40, 0x10, 3, 1),	/* MSDC0_DAT4 */
	PINS_FIELD16(131, 131, 0xc50, 0x10, 3, 1),	/* MSDC0_RSTB */
	PINS_FIELD16(132, 132, 0xc10, 0x10, 11, 1),	/* MSDC0_CMD */
	PINS_FIELD16(133, 133, 0xc00, 0x10, 11, 1),	/* MSDC0_CLK */
	PINS_FIELD16(134, 134, 0xc30, 0x10, 15, 1),	/* MSDC0_DAT3 */
	PINS_FIELD16(135, 135, 0xc30, 0x10, 11, 1),	/* MSDC0_DAT2 */
	PINS_FIELD16(136, 136, 0xc30, 0x10, 7, 1),	/* MSDC0_DAT1 */
	PINS_FIELD16(137, 137, 0xc30, 0x10, 3, 1),	/* MSDC0_DAT0 */
	PINS_FIELD16(138, 141, 0x930, 0x10, 9, 1),	/* CEC - HDMISD */
	PINS_FIELD16(142, 142, 0x920, 0x10, 13, 1),	/* EINT21 */
	PINS_FIELD16(143, 143, 0xf40, 0x10, 15, 1),	/* MSDC3_DAT7 */
	PINS_FIELD16(144, 144, 0xf40, 0x10, 11, 1),	/* MSDC3_DAT6 */
	PINS_FIELD16(145, 145, 0xf40, 0x10, 7, 1),	/* MSDC3_DAT5 */
	PINS_FIELD16(146, 146, 0xf40, 0x10, 3, 1),	/* MSDC3_DAT4 */
	PINS_FIELD16(147, 147, 0xf50, 0x10, 3, 1),	/* MSDC3_RSTB */
	PINS_FIELD16(148, 148, 0xf10, 0x10, 11, 1),	/* MSDC3_CMD */
	PINS_FIELD16(149, 149, 0xf00, 0x10, 11, 1),	/* MSDC3_CLK */
	PINS_FIELD16(150, 150, 0xf30, 0x10, 15, 1),	/* MSDC3_DAT3 */
	PINS_FIELD16(151, 151, 0xf30, 0x10, 11, 1),	/* MSDC3_DAT2 */
	PINS_FIELD16(152, 152, 0xf30, 0x10, 7, 1),	/* MSDC3_DAT1 */
	PINS_FIELD16(153, 153, 0xf30, 0x10, 3, 1),	/* MSDC3_DAT0 */
	PINS_FIELD16(154, 154, 0xf50, 0x10, 7, 1),	/* MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_pullen_range[] = {
	PIN_FIELD16(0, 32, 0x100, 0x10, 0, 1),		/* PWRAP_SPI0_MI - EINT10 */
	PIN_FIELD16(39, 45, 0x120, 0x10, 7, 1),		/* JTMS - EINT13 */
	PIN_FIELD16(50, 84, 0x130, 0x10, 2, 1),		/* EINT18 - DSI_TE */
	PIN_FIELD16(117, 120, 0x170, 0x10, 5, 1),	/* CMDAT0 - CMPCLK */
	PIN_FIELD16(138, 141, 0x180, 0x10, 10, 1),	/* CEC - HDMISD */
};

static const struct mtk_pin_field_calc mt8163_pin_pullsel_range[] = {
	PIN_FIELD16(0, 32, 0x200, 0x10, 0, 1),		/* PWRAP_SPI0_MI - EINT10 */
	PIN_FIELD16(39, 45, 0x220, 0x10, 7, 1),		/* JTMS - EINT13 */
	PIN_FIELD16(50, 84, 0x230, 0x10, 2, 1),		/* EINT18 - DSI_TE */
	PIN_FIELD16(117, 120, 0x270, 0x10, 5, 1),	/* CMDAT0 - CMPCLK */
	PIN_FIELD16(138, 141, 0x280, 0x10, 10, 1),	/* CEC - HDMISD */
};

static const struct mtk_pin_field_calc mt8163_pin_drv_range[] = {
	PINS_FIELD16(0, 6, 0xb00, 0x10, 1, 2),		/* PWRAP_SPI0_MI - PWRAP_SPI0_CSN2 */
	PINS_FIELD16(7, 9, 0xb00, 0x10, 13, 2),		/* AUD_CLK_MOSI - AUD_DAT_MOSI */
	PINS_FIELD16(10, 13, 0xb00, 0x10, 9, 2),	/* RTC32K_CK - SRCLKENAI */
	PINS_FIELD16(14, 17, 0xb10, 0x10, 5, 2),	/* URXD2 - UTXD3 */
	PINS_FIELD16(18, 21, 0xb10, 0x10, 9, 2),	/* PCM_CLK - PCM_TX */
	PINS_FIELD16(22, 26, 0xb20, 0x10, 1, 2),	/* EINT0 - EINT4 */
	PINS_FIELD16(27, 32, 0xb20, 0x10, 5, 2),	/* EINT5 - EINT10 */
	PINS_FIELD16(33, 33, 0xb30, 0x10, 5, 2),	/* KPROW0 */
	PINS_FIELD16(34, 38, 0xb30, 0x10, 9, 2),	/* KPROW1 - KPCOL2 */
	PINS_FIELD16(39, 42, 0xb30, 0x10, 13, 2),	/* JTMS - JTDO */
	PINS_FIELD16(43, 45, 0xb40, 0x10, 13, 2),	/* EINT11 - EINT13 */
	PINS_FIELD16(46, 49, 0xb50, 0x10, 0, 3),	/* EINT14 - EINT17 */
	PINS_FIELD16(50, 52, 0xb70, 0x10, 1, 2),	/* EINT18 - EINT20 */
	PINS_FIELD16(53, 56, 0xb50, 0x10, 13, 2),	/* SPI_CS - SPI_MO */
	PINS_FIELD16(59, 59, 0xb40, 0x10, 5, 2),	/* DISP_PWM */
	PINS_FIELD16(60, 62, 0xb40, 0x10, 1, 2),	/* WB_RSTB - F2W_CLK */
	PINS_FIELD16(63, 65, 0xb40, 0x10, 5, 2),	/* WB_SCLK - WB_SEN */
	PINS_FIELD16(66, 71, 0xb40, 0x10, 9, 2),	/* WB_CRTL0 - WB_CRTL5 */
	PINS_FIELD16(72, 74, 0xb50, 0x10, 5, 2),	/* I2S_DATA_IN - I2S_BCK */
	PINS_FIELD16(79, 84, 0xb50, 0x10, 9, 2),	/* URXD0 - DSI_TE */
	PINS_FIELD16(85, 85, 0xce0, 0x10, 0, 3),	/* MSDC2_CMD */
	PINS_FIELD16(86, 86, 0xcd0, 0x10, 0, 3),	/* MSDC2_CLK */
	PINS_FIELD16(87, 90, 0xcf0, 0x10, 0, 3),	/* MSDC2_DAT0 - MSDC2_DAT3 */
	PINS_FIELD16(117, 120, 0xb60, 0x10, 13, 2),	/* CMDAT0 - CMPCLK */
	PINS_FIELD16(121, 121, 0xc80, 0x10, 0, 3),	/* MSDC1_CMD */
	PINS_FIELD16(122, 122, 0xc70, 0x10, 0, 3),	/* MSDC1_CLK */
	PINS_FIELD16(123, 126, 0xc90, 0x10, 0, 3),	/* MSDC1_DAT0 - MSDC1_DAT3 */
	PINS_FIELD16(127, 131, 0xc20, 0x10, 0, 3),	/* MSDC0_DAT7 - MSDC0_RSTB */
	PINS_FIELD16(132, 132, 0xc10, 0x10, 0, 3),	/* MSDC0_CMD */
	PINS_FIELD16(133, 133, 0xc00, 0x10, 0, 3),	/* MSDC0_CLK */
	PINS_FIELD16(134, 137, 0xc20, 0x10, 0, 3),	/* MSDC0_DAT3 - MSDC0_DAT0 */
	PINS_FIELD16(142, 142, 0xb50, 0x10, 0, 3),	/* EINT21 */
	PINS_FIELD16(143, 147, 0xf20, 0x10, 0, 3),	/* MSDC3_DAT7 - MSDC3_RSTB */
	PINS_FIELD16(148, 148, 0xf10, 0x10, 0, 3),	/* MSDC3_CMD */
	PINS_FIELD16(149, 149, 0xf00, 0x10, 0, 3),	/* MSDC3_CLK */
	PINS_FIELD16(150, 154, 0xf20, 0x10, 0, 3),	/* MSDC3_DAT3 - MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_pupd_range[] = {
	PIN_FIELD16(33, 33, 0xd90, 0x10, 2, 1),		/* KPROW0 */
	PIN_FIELD16(34, 34, 0xd90, 0x10, 6, 1),		/* KPROW1 */
	PIN_FIELD16(35, 35, 0xd90, 0x10, 10, 1),	/* KPROW2 */
	PIN_FIELD16(36, 36, 0xda0, 0x10, 2, 1),		/* KPCOL0 */
	PIN_FIELD16(37, 37, 0xda0, 0x10, 6, 1),		/* KPCOL1 */
	PIN_FIELD16(38, 38, 0xda0, 0x10, 10, 1),	/* KPCOL2 */
	PIN_FIELD16(46, 46, 0xdb0, 0x10, 2, 1),		/* EINT14 */
	PIN_FIELD16(47, 47, 0xdb0, 0x10, 6, 1),		/* EINT15 */
	PIN_FIELD16(48, 48, 0xdb0, 0x10, 10, 1),	/* EINT16 */
	PIN_FIELD16(49, 49, 0xdb0, 0x10, 14, 1),	/* EINT17 */
	PIN_FIELD16(85, 85, 0xce0, 0x10, 8, 1),		/* MSDC2_CMD */
	PIN_FIELD16(86, 86, 0xcd0, 0x10, 8, 1),		/* MSDC2_CLK */
	PIN_FIELD16(87, 87, 0xd00, 0x10, 0, 1),		/* MSDC2_DAT0 */
	PIN_FIELD16(88, 88, 0xd00, 0x10, 4, 1),		/* MSDC2_DAT1 */
	PIN_FIELD16(89, 89, 0xd00, 0x10, 8, 1),		/* MSDC2_DAT2 */
	PIN_FIELD16(90, 90, 0xd00, 0x10, 12, 1),	/* MSDC2_DAT3 */
	PIN_FIELD16(121, 121, 0xc80, 0x10, 8, 1),	/* MSDC1_CMD */
	PIN_FIELD16(122, 122, 0xc70, 0x10, 8, 1),	/* MSDC1_CLK */
	PIN_FIELD16(123, 123, 0xca0, 0x10, 0, 1),	/* MSDC1_DAT0 */
	PIN_FIELD16(124, 124, 0xca0, 0x10, 4, 1),	/* MSDC1_DAT1 */
	PIN_FIELD16(125, 125, 0xca0, 0x10, 8, 1),	/* MSDC1_DAT2 */
	PIN_FIELD16(126, 126, 0xca0, 0x10, 12, 1),	/* MSDC1_DAT3 */
	PIN_FIELD16(127, 127, 0xc40, 0x10, 12, 1),	/* MSDC0_DAT7 */
	PIN_FIELD16(128, 128, 0xc40, 0x10, 8, 1),	/* MSDC0_DAT6 */
	PIN_FIELD16(129, 129, 0xc40, 0x10, 4, 1),	/* MSDC0_DAT5 */
	PIN_FIELD16(130, 130, 0xc40, 0x10, 0, 1),	/* MSDC0_DAT4 */
	PIN_FIELD16(131, 131, 0xc50, 0x10, 0, 1),	/* MSDC0_RSTB */
	PIN_FIELD16(132, 132, 0xc10, 0x10, 8, 1),	/* MSDC0_CMD */
	PIN_FIELD16(133, 133, 0xc00, 0x10, 8, 1),	/* MSDC0_CLK */
	PIN_FIELD16(134, 134, 0xc30, 0x10, 12, 1),	/* MSDC0_DAT3 */
	PIN_FIELD16(135, 135, 0xc30, 0x10, 8, 1),	/* MSDC0_DAT2 */
	PIN_FIELD16(136, 136, 0xc30, 0x10, 4, 1),	/* MSDC0_DAT1 */
	PIN_FIELD16(137, 137, 0xc30, 0x10, 0, 1),	/* MSDC0_DAT0 */
	PIN_FIELD16(142, 142, 0xdc0, 0x10, 2, 1),	/* EINT21 */
	PIN_FIELD16(143, 143, 0xf40, 0x10, 12, 1),	/* MSDC3_DAT7 */
	PIN_FIELD16(144, 144, 0xf40, 0x10, 8, 1),	/* MSDC3_DAT6 */
	PIN_FIELD16(145, 145, 0xf40, 0x10, 4, 1),	/* MSDC3_DAT5 */
	PIN_FIELD16(146, 146, 0xf40, 0x10, 0, 1),	/* MSDC3_DAT4 */
	PIN_FIELD16(147, 147, 0xf50, 0x10, 0, 1),	/* MSDC3_RSTB */
	PIN_FIELD16(148, 148, 0xf10, 0x10, 8, 1),	/* MSDC3_CMD */
	PIN_FIELD16(149, 149, 0xf00, 0x10, 8, 1),	/* MSDC3_CLK */
	PIN_FIELD16(150, 150, 0xf30, 0x10, 12, 1),	/* MSDC3_DAT3 */
	PIN_FIELD16(151, 151, 0xf30, 0x10, 8, 1),	/* MSDC3_DAT2 */
	PIN_FIELD16(152, 152, 0xf30, 0x10, 4, 1),	/* MSDC3_DAT1 */
	PIN_FIELD16(153, 153, 0xf30, 0x10, 0, 1),	/* MSDC3_DAT0 */
	PIN_FIELD16(154, 154, 0xf50, 0x10, 4, 1),	/* MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_r0_range[] = {
	PIN_FIELD16(33, 33, 0xd90, 0x10, 0, 1),		/* KPROW0 */
	PIN_FIELD16(34, 34, 0xd90, 0x10, 4, 1),		/* KPROW1 */
	PIN_FIELD16(35, 35, 0xd90, 0x10, 8, 1),		/* KPROW2 */
	PIN_FIELD16(36, 36, 0xda0, 0x10, 0, 1),		/* KPCOL0 */
	PIN_FIELD16(37, 37, 0xda0, 0x10, 4, 1),		/* KPCOL1 */
	PIN_FIELD16(38, 38, 0xda0, 0x10, 8, 1),		/* KPCOL2 */
	PIN_FIELD16(46, 46, 0xdb0, 0x10, 0, 1),		/* EINT14 */
	PIN_FIELD16(47, 47, 0xdb0, 0x10, 4, 1),		/* EINT15 */
	PIN_FIELD16(48, 48, 0xdb0, 0x10, 8, 1),		/* EINT16 */
	PIN_FIELD16(49, 49, 0xdb0, 0x10, 12, 1),	/* EINT17 */
	PIN_FIELD16(85, 85, 0xce0, 0x10, 10, 1),	/* MSDC2_CMD */
	PIN_FIELD16(86, 86, 0xcd0, 0x10, 10, 1),	/* MSDC2_CLK */
	PIN_FIELD16(87, 87, 0xd00, 0x10, 2, 1),		/* MSDC2_DAT0 */
	PIN_FIELD16(88, 88, 0xd00, 0x10, 6, 1),		/* MSDC2_DAT1 */
	PIN_FIELD16(89, 89, 0xd00, 0x10, 10, 1),	/* MSDC2_DAT2 */
	PIN_FIELD16(90, 90, 0xd00, 0x10, 14, 1),	/* MSDC2_DAT3 */
	PIN_FIELD16(121, 121, 0xc80, 0x10, 10, 1),	/* MSDC1_CMD */
	PIN_FIELD16(122, 122, 0xc70, 0x10, 10, 1),	/* MSDC1_CLK */
	PIN_FIELD16(123, 123, 0xca0, 0x10, 2, 1),	/* MSDC1_DAT0 */
	PIN_FIELD16(124, 124, 0xca0, 0x10, 6, 1),	/* MSDC1_DAT1 */
	PIN_FIELD16(125, 125, 0xca0, 0x10, 10, 1),	/* MSDC1_DAT2 */
	PIN_FIELD16(126, 126, 0xca0, 0x10, 14, 1),	/* MSDC1_DAT3 */
	PIN_FIELD16(127, 127, 0xc40, 0x10, 14, 1),	/* MSDC0_DAT7 */
	PIN_FIELD16(128, 128, 0xc40, 0x10, 10, 1),	/* MSDC0_DAT6 */
	PIN_FIELD16(129, 129, 0xc40, 0x10, 6, 1),	/* MSDC0_DAT5 */
	PIN_FIELD16(130, 130, 0xc40, 0x10, 2, 1),	/* MSDC0_DAT4 */
	PIN_FIELD16(131, 131, 0xc50, 0x10, 2, 1),	/* MSDC0_RSTB */
	PIN_FIELD16(132, 132, 0xc10, 0x10, 10, 1),	/* MSDC0_CMD */
	PIN_FIELD16(133, 133, 0xc00, 0x10, 10, 1),	/* MSDC0_CLK */
	PIN_FIELD16(134, 134, 0xc30, 0x10, 14, 1),	/* MSDC0_DAT3 */
	PIN_FIELD16(135, 135, 0xc30, 0x10, 10, 1),	/* MSDC0_DAT2 */
	PIN_FIELD16(136, 136, 0xc30, 0x10, 6, 1),	/* MSDC0_DAT1 */
	PIN_FIELD16(137, 137, 0xc30, 0x10, 2, 1),	/* MSDC0_DAT0 */
	PIN_FIELD16(142, 142, 0xdc0, 0x10, 0, 1),	/* EINT21 */
	PIN_FIELD16(143, 143, 0xf40, 0x10, 14, 1),	/* MSDC3_DAT7 */
	PIN_FIELD16(144, 144, 0xf40, 0x10, 10, 1),	/* MSDC3_DAT6 */
	PIN_FIELD16(145, 145, 0xf40, 0x10, 6, 1),	/* MSDC3_DAT5 */
	PIN_FIELD16(146, 146, 0xf40, 0x10, 2, 1),	/* MSDC3_DAT4 */
	PIN_FIELD16(147, 147, 0xf50, 0x10, 2, 1),	/* MSDC3_RSTB */
	PIN_FIELD16(148, 148, 0xf10, 0x10, 10, 1),	/* MSDC3_CMD */
	PIN_FIELD16(149, 149, 0xf00, 0x10, 10, 1),	/* MSDC3_CLK */
	PIN_FIELD16(150, 150, 0xf30, 0x10, 14, 1),	/* MSDC3_DAT3 */
	PIN_FIELD16(151, 151, 0xf30, 0x10, 10, 1),	/* MSDC3_DAT2 */
	PIN_FIELD16(152, 152, 0xf30, 0x10, 6, 1),	/* MSDC3_DAT1 */
	PIN_FIELD16(153, 153, 0xf30, 0x10, 2, 1),	/* MSDC3_DAT0 */
	PIN_FIELD16(154, 154, 0xf50, 0x10, 6, 1),	/* MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_r1_range[] = {
	PIN_FIELD16(33, 33, 0xd90, 0x10, 1, 1),		/* KPROW0 */
	PIN_FIELD16(34, 34, 0xd90, 0x10, 5, 1),		/* KPROW1 */
	PIN_FIELD16(35, 35, 0xd90, 0x10, 9, 1),		/* KPROW2 */
	PIN_FIELD16(36, 36, 0xda0, 0x10, 1, 1),		/* KPCOL0 */
	PIN_FIELD16(37, 37, 0xda0, 0x10, 5, 1),		/* KPCOL1 */
	PIN_FIELD16(38, 38, 0xda0, 0x10, 9, 1),		/* KPCOL2 */
	PIN_FIELD16(46, 46, 0xdb0, 0x10, 1, 1),		/* EINT14 */
	PIN_FIELD16(47, 47, 0xdb0, 0x10, 5, 1),		/* EINT15 */
	PIN_FIELD16(48, 48, 0xdb0, 0x10, 9, 1),		/* EINT16 */
	PIN_FIELD16(49, 49, 0xdb0, 0x10, 13, 1),	/* EINT17 */
	PIN_FIELD16(85, 85, 0xce0, 0x10, 9, 1),		/* MSDC2_CMD */
	PIN_FIELD16(86, 86, 0xcd0, 0x10, 9, 1),		/* MSDC2_CLK */
	PIN_FIELD16(87, 87, 0xd00, 0x10, 1, 1),		/* MSDC2_DAT0 */
	PIN_FIELD16(88, 88, 0xd00, 0x10, 5, 1),		/* MSDC2_DAT1 */
	PIN_FIELD16(89, 89, 0xd00, 0x10, 9, 1),		/* MSDC2_DAT2 */
	PIN_FIELD16(90, 90, 0xd00, 0x10, 13, 1),	/* MSDC2_DAT3 */
	PIN_FIELD16(121, 121, 0xc80, 0x10, 9, 1),	/* MSDC1_CMD */
	PIN_FIELD16(122, 122, 0xc70, 0x10, 9, 1),	/* MSDC1_CLK */
	PIN_FIELD16(123, 123, 0xca0, 0x10, 1, 1),	/* MSDC1_DAT0 */
	PIN_FIELD16(124, 124, 0xca0, 0x10, 5, 1),	/* MSDC1_DAT1 */
	PIN_FIELD16(125, 125, 0xca0, 0x10, 9, 1),	/* MSDC1_DAT2 */
	PIN_FIELD16(126, 126, 0xca0, 0x10, 13, 1),	/* MSDC1_DAT3 */
	PIN_FIELD16(127, 127, 0xc40, 0x10, 13, 1),	/* MSDC0_DAT7 */
	PIN_FIELD16(128, 128, 0xc40, 0x10, 9, 1),	/* MSDC0_DAT6 */
	PIN_FIELD16(129, 129, 0xc40, 0x10, 5, 1),	/* MSDC0_DAT5 */
	PIN_FIELD16(130, 130, 0xc40, 0x10, 1, 1),	/* MSDC0_DAT4 */
	PIN_FIELD16(131, 131, 0xc50, 0x10, 1, 1),	/* MSDC0_RSTB */
	PIN_FIELD16(132, 132, 0xc10, 0x10, 9, 1),	/* MSDC0_CMD */
	PIN_FIELD16(133, 133, 0xc00, 0x10, 9, 1),	/* MSDC0_CLK */
	PIN_FIELD16(134, 134, 0xc30, 0x10, 13, 1),	/* MSDC0_DAT3 */
	PIN_FIELD16(135, 135, 0xc30, 0x10, 9, 1),	/* MSDC0_DAT2 */
	PIN_FIELD16(136, 136, 0xc30, 0x10, 5, 1),	/* MSDC0_DAT1 */
	PIN_FIELD16(137, 137, 0xc30, 0x10, 1, 1),	/* MSDC0_DAT0 */
	PIN_FIELD16(142, 142, 0xdc0, 0x10, 1, 1),	/* EINT21 */
	PIN_FIELD16(143, 143, 0xf40, 0x10, 13, 1),	/* MSDC3_DAT7 */
	PIN_FIELD16(144, 144, 0xf40, 0x10, 9, 1),	/* MSDC3_DAT6 */
	PIN_FIELD16(145, 145, 0xf40, 0x10, 5, 1),	/* MSDC3_DAT5 */
	PIN_FIELD16(146, 146, 0xf40, 0x10, 1, 1),	/* MSDC3_DAT4 */
	PIN_FIELD16(147, 147, 0xf50, 0x10, 1, 1),	/* MSDC3_RSTB */
	PIN_FIELD16(148, 148, 0xf10, 0x10, 9, 1),	/* MSDC3_CMD */
	PIN_FIELD16(149, 149, 0xf00, 0x10, 9, 1),	/* MSDC3_CLK */
	PIN_FIELD16(150, 150, 0xf30, 0x10, 13, 1),	/* MSDC3_DAT3 */
	PIN_FIELD16(151, 151, 0xf30, 0x10, 9, 1),	/* MSDC3_DAT2 */
	PIN_FIELD16(152, 152, 0xf30, 0x10, 5, 1),	/* MSDC3_DAT1 */
	PIN_FIELD16(153, 153, 0xf30, 0x10, 1, 1),	/* MSDC3_DAT0 */
	PIN_FIELD16(154, 154, 0xf50, 0x10, 5, 1),	/* MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_ies_range[] = {
	PINS_FIELD16(0, 9, 0x900, 0x10, 0, 1),		/* PWRAP_SPI0_MI - AUD_DAT_MOSI */
	PINS_FIELD16(10, 13, 0x900, 0x10, 1, 1),	/* RTC32K_CK - SRCLKENAI */
	PINS_FIELD16(14, 28, 0x900, 0x10, 2, 1),	/* URXD2 - EINT6 */
	PINS_FIELD16(29, 32, 0x900, 0x10, 3, 1),	/* EINT7 - EINT10 */
	PINS_FIELD16(33, 33, 0x910, 0x10, 11, 1),	/* KPROW0 */
	PINS_FIELD16(34, 38, 0x900, 0x10, 10, 1),	/* KPROW1 - KPCOL2 */
	PINS_FIELD16(39, 42, 0x900, 0x10, 11, 1),	/* JTMS - JTDO */
	PINS_FIELD16(43, 45, 0x900, 0x10, 12, 1),	/* EINT11 - EINT13 */
	PINS_FIELD16(46, 49, 0x900, 0x10, 13, 1),	/* EINT14 - EINT17 */
	PINS_FIELD16(50, 52, 0x910, 0x10, 10, 1),	/* EINT18 - EINT20 */
	PINS_FIELD16(53, 56, 0x900, 0x10, 14, 1),	/* SPI_CS - SPI_MO */
	PINS_FIELD16(57, 58, 0x910, 0x10, 0, 1),	/* SDA1 - SCL1 */
	PINS_FIELD16(59, 65, 0x910, 0x10, 2, 1),	/* DISP_PWM - WB_SEN */
	PINS_FIELD16(66, 71, 0x910, 0x10, 3, 1),	/* WB_CRTL0 - WB_CRTL5 */
	PINS_FIELD16(72, 74, 0x910, 0x10, 4, 1),	/* I2S_DATA_IN - I2S_BCK */
	PINS_FIELD16(75, 76, 0x900, 0x10, 15, 1),	/* SDA0 - SCL0 */
	PINS_FIELD16(77, 78, 0x910, 0x10, 1, 1),	/* SDA2 - SCL2 */
	PINS_FIELD16(79, 82, 0x910, 0x10, 5, 1),	/* URXD0 - UTXD1 */
	PINS_FIELD16(83, 84, 0x910, 0x10, 6, 1),	/* LCM_RST - DSI_TE */
	PINS_FIELD16(85, 85, 0xce0, 0x10, 4, 1),	/* MSDC2_CMD */
	PINS_FIELD16(86, 86, 0xcd0, 0x10, 4, 1),	/* MSDC2_CLK */
	PINS_FIELD16(87, 90, 0xcf0, 0x10, 4, 1),	/* MSDC2_DAT0 - MSDC2_DAT3 */
	PINS_FIELD16(117, 120, 0x910, 0x10, 7, 1),	/* CMDAT0 - CMPCLK */
	PINS_FIELD16(121, 121, 0xc80, 0x10, 4, 1),	/* MSDC1_CMD */
	PINS_FIELD16(122, 122, 0xc70, 0x10, 4, 1),	/* MSDC1_CLK */
	PINS_FIELD16(123, 126, 0xc90, 0x10, 4, 1),	/* MSDC1_DAT0 - MSDC1_DAT3 */
	PINS_FIELD16(127, 131, 0xc20, 0x10, 4, 1),	/* MSDC0_DAT7 - MSDC0_RSTB */
	PINS_FIELD16(132, 132, 0xc10, 0x10, 4, 1),	/* MSDC0_CMD */
	PINS_FIELD16(133, 133, 0xc00, 0x10, 4, 1),	/* MSDC0_CLK */
	PINS_FIELD16(134, 137, 0xc20, 0x10, 4, 1),	/* MSDC0_DAT3 - MSDC0_DAT0 */
	PINS_FIELD16(138, 141, 0x910, 0x10, 9, 1),	/* CEC - HDMISD */
	PINS_FIELD16(142, 142, 0x900, 0x10, 13, 1),	/* EINT21 */
	PINS_FIELD16(143, 147, 0xf20, 0x10, 4, 1),	/* MSDC3_DAT7 - MSDC3_RSTB */
	PINS_FIELD16(148, 148, 0xf10, 0x10, 4, 1),	/* MSDC3_CMD */
	PINS_FIELD16(149, 149, 0xf00, 0x10, 4, 1),	/* MSDC3_CLK */
	PINS_FIELD16(150, 154, 0xf20, 0x10, 4, 1),	/* MSDC3_DAT3 - MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_tdsel_range[] = {
	PINS_FIELD16(14, 32, 0xd50, 0x10, 0, 4),	/* URXD2 - EINT10 */
	PINS_FIELD16(43, 45, 0xd60, 0x10, 0, 4),	/* EINT11 - EINT13 */
	PINS_FIELD16(46, 49, 0xd70, 0x10, 0, 4),	/* EINT14 - EINT17 */
	PINS_FIELD16(85, 90, 0xd20, 0x10, 0, 4),	/* MSDC2_CMD - MSDC2_DAT3 */
	PINS_FIELD16(121, 126, 0xcc0, 0x10, 0, 4),	/* MSDC1_CMD - MSDC1_DAT3 */
	PINS_FIELD16(127, 137, 0xc60, 0x10, 0, 4),	/* MSDC0_DAT7 - MSDC0_DAT0 */
	PINS_FIELD16(142, 142, 0xd70, 0x10, 0, 4),	/* EINT21 */
	PINS_FIELD16(143, 154, 0xf60, 0x10, 0, 4),	/* MSDC3_DAT7 - MSDC3_DSL */
};

static const struct mtk_pin_field_calc mt8163_pin_rdsel_range[] = {
	PINS_FIELD16(14, 32, 0xd50, 0x10, 4, 6),	/* URXD2 - EINT10 */
	PINS_FIELD16(43, 45, 0xd60, 0x10, 4, 6),	/* EINT11 - EINT13 */
	PINS_FIELD16(46, 49, 0xd70, 0x10, 4, 6),	/* EINT14 - EINT17 */
	PINS_FIELD16(85, 90, 0xd20, 0x10, 4, 6),	/* MSDC2_CMD - MSDC2_DAT3 */
	PINS_FIELD16(121, 126, 0xcc0, 0x10, 4, 6),	/* MSDC1_CMD - MSDC1_DAT3 */
	PINS_FIELD16(127, 137, 0xc60, 0x10, 4, 6),	/* MSDC0_DAT7 - MSDC0_DAT0 */
	PINS_FIELD16(142, 142, 0xd70, 0x10, 4, 6),	/* EINT21 */
	PINS_FIELD16(143, 154, 0xf60, 0x10, 4, 6),	/* MSDC3_DAT7 - MSDC3_DSL */
};

static const unsigned int mt8163_pull_type[] = {
	[0 ... 32] = MTK_PULL_PULLSEL_TYPE,		/* PWRAP_SPI0_MI - EINT10 */
	[33 ... 38] = MTK_PULL_PUPD_R1R0_TYPE,		/* KPROW0 - KPCOL2 */
	[39 ... 45] = MTK_PULL_PULLSEL_TYPE,		/* JTMS - EINT13 */
	[46 ... 49] = MTK_PULL_PUPD_R1R0_TYPE,		/* EINT14 - EINT17 */
	[50 ... 84] = MTK_PULL_PULLSEL_TYPE,		/* EINT18 - DSI_TE */
	[85 ... 90] = MTK_PULL_PUPD_R1R0_TYPE,		/* MSDC2_CMD - MSDC2_DAT3 */
	/* MIPI pins have no pull control in the GPIO block */
	[91 ... 100] = 0,				/* TDN3 - TDP0 */
	[101 ... 116] = 0,				/* RDN0 - RDP0_A */
	[117 ... 120] = MTK_PULL_PULLSEL_TYPE,		/* CMDAT0 - CMPCLK */
	[121 ... 137] = MTK_PULL_PUPD_R1R0_TYPE,	/* MSDC1_CMD - MSDC0_DAT0 */
	[138 ... 141] = MTK_PULL_PULLSEL_TYPE,		/* CEC - HDMISD */
	[142 ... 154] = MTK_PULL_PUPD_R1R0_TYPE,	/* EINT21 - MSDC3_DSL */
	/* No pull resistors for virtual EINT pins */
	[155 ... 156] = 0,				/* IDDIG, VBUSVALID */
};

static const struct mtk_pin_reg_calc mt8163_reg_cals[PINCTRL_PIN_REG_MAX] = {
	[PINCTRL_PIN_REG_MODE] = MTK_RANGE(mt8163_pin_mode_range),
	[PINCTRL_PIN_REG_DIR] = MTK_RANGE(mt8163_pin_dir_range),
	[PINCTRL_PIN_REG_DI] = MTK_RANGE(mt8163_pin_di_range),
	[PINCTRL_PIN_REG_DO] = MTK_RANGE(mt8163_pin_do_range),
	[PINCTRL_PIN_REG_SR] = MTK_RANGE(mt8163_pin_sr_range),
	[PINCTRL_PIN_REG_SMT] = MTK_RANGE(mt8163_pin_smt_range),
	[PINCTRL_PIN_REG_PULLEN] = MTK_RANGE(mt8163_pin_pullen_range),
	[PINCTRL_PIN_REG_PULLSEL] = MTK_RANGE(mt8163_pin_pullsel_range),
	[PINCTRL_PIN_REG_DRV] = MTK_RANGE(mt8163_pin_drv_range),
	[PINCTRL_PIN_REG_PUPD] = MTK_RANGE(mt8163_pin_pupd_range),
	[PINCTRL_PIN_REG_R0] = MTK_RANGE(mt8163_pin_r0_range),
	[PINCTRL_PIN_REG_R1] = MTK_RANGE(mt8163_pin_r1_range),
	[PINCTRL_PIN_REG_IES] = MTK_RANGE(mt8163_pin_ies_range),
	[PINCTRL_PIN_REG_TDSEL] = MTK_RANGE(mt8163_pin_tdsel_range),
	[PINCTRL_PIN_REG_RDSEL] = MTK_RANGE(mt8163_pin_rdsel_range),
};

static const struct mtk_eint_hw mt8163_eint_hw = {
	.port_mask = 7,
	.ports     = 6,
	.ap_num    = 169,
	.db_cnt    = 64,
	.db_time   = debounce_time_mt6795,
};

static const struct mtk_pin_soc mt8163_data = {
	.reg_cal = mt8163_reg_cals,
	.pins = mtk_pins_mt8163,
	.npins = ARRAY_SIZE(mtk_pins_mt8163),
	.ngrps = ARRAY_SIZE(mtk_pins_mt8163),
	.nfuncs = 8,
	.eint_hw = &mt8163_eint_hw,
	.gpio_m = 0,
	.base_names = mtk_default_register_base_names,
	.nbase_names = ARRAY_SIZE(mtk_default_register_base_names),
	.pull_type = mt8163_pull_type,
	.bias_set_combo = mtk_pinconf_bias_set_combo,
	.bias_get_combo = mtk_pinconf_bias_get_combo,
	.drive_set = mtk_pinconf_drive_set_rev1,
	.drive_get = mtk_pinconf_drive_get_rev1,
};

static const struct of_device_id mt8163_pinctrl_match[] = {
	{ .compatible = "mediatek,mt8163-pinctrl", .data = &mt8163_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt8163_pinctrl_match);

static struct platform_driver mt8163_pinctrl_driver = {
	.probe = mtk_paris_pinctrl_probe,
	.driver = {
		.name = "mt8163-pinctrl",
		.of_match_table = mt8163_pinctrl_match,
		.pm = pm_sleep_ptr(&mtk_paris_pinctrl_pm_ops),
	},
};
module_platform_driver(mt8163_pinctrl_driver);

MODULE_AUTHOR("Ben Grisdale <bengris32@protonmail.ch>");
MODULE_DESCRIPTION("MediaTek MT8163 pinctrl driver");
MODULE_LICENSE("GPL");
