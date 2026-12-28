// SPDX-License-Identifier: GPL-2.0
/*
 * Unit tests for IIO channel info writes.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <kunit/visibility.h>

#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/types.h>
#include <linux/string.h>

#include "../iio_core.h"

#define IIO_TEST_UNSUPPORTED_FMT	IIO_VAL_FRACTIONAL

struct iio_test_write_priv {
	int fmt;
	int ret;
	int val;
	int val2;
	bool called;
};

struct iio_test_write_ctx {
	struct iio_dev *indio_dev;
	struct iio_chan_attr attr;
};

static int iio_test_write_raw_get_fmt(struct iio_dev *indio_dev,
				      struct iio_chan_spec const *chan,
				      long mask)
{
	struct iio_test_write_priv *priv = iio_priv(indio_dev);

	return priv->fmt;
}

static int iio_test_write_raw(struct iio_dev *indio_dev,
			      struct iio_chan_spec const *chan,
			      int val, int val2, long mask)
{
	struct iio_test_write_priv *priv = iio_priv(indio_dev);

	priv->val = val;
	priv->val2 = val2;
	priv->called = true;

	return priv->ret;
}

static const struct iio_info iio_test_write_info = {
	.write_raw = iio_test_write_raw,
	.write_raw_get_fmt = iio_test_write_raw_get_fmt,
};

static const struct iio_info iio_test_write_info_no_fmt = {
	.write_raw = iio_test_write_raw,
};

static const struct iio_info iio_test_write_info_no_write = {
};

static const struct iio_chan_spec iio_test_write_chan = {
	.type = IIO_VOLTAGE,
	.indexed = 1,
	.info_mask_separate = BIT(IIO_CHAN_INFO_SCALE),
};

static int iio_test_write_init(struct kunit *test)
{
	struct iio_test_write_ctx *ctx;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dev = kunit_device_register(test, "iio-test-channel-write");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ctx->indio_dev = devm_iio_device_alloc(dev,
					       sizeof(struct iio_test_write_priv));
	KUNIT_ASSERT_NOT_NULL(test, ctx->indio_dev);
	ctx->indio_dev->info = &iio_test_write_info;

	ctx->attr.c = &iio_test_write_chan;
	ctx->attr.iio_attr.address = IIO_CHAN_INFO_SCALE;

	test->priv = ctx;

	return 0;
}

static struct iio_test_write_priv *iio_test_write_priv(struct kunit *test)
{
	struct iio_test_write_ctx *ctx = test->priv;

	return iio_priv(ctx->indio_dev);
}

static ssize_t iio_test_write(struct kunit *test, int fmt, const char *str)
{
	struct iio_test_write_ctx *ctx = test->priv;
	struct iio_test_write_priv *priv = iio_priv(ctx->indio_dev);

	priv->fmt = fmt;
	priv->called = false;
	priv->val = 0xdead;
	priv->val2 = 0xbeef;

	return iio_write_channel_info(&ctx->indio_dev->dev, &ctx->attr.iio_attr.dev_attr,
				      str, strlen(str));
}

#define EXPECT_WRITE(_test, _fmt, _str, _val, _val2) do {			\
		struct kunit *__test = (_test);					\
		struct iio_test_write_priv *__priv;				\
		const char *__str = (_str);					\
		ssize_t __len = strlen(__str);					\
		ssize_t __ret;							\
										\
		__ret = iio_test_write(__test, (_fmt), __str);			\
		__priv = iio_test_write_priv(__test);				\
		KUNIT_EXPECT_EQ_MSG(__test, __ret, __len,			\
				    "input: \"%s\"", __str);			\
		KUNIT_EXPECT_TRUE_MSG(__test, __priv->called,			\
				      "input: \"%s\"", __str);			\
		KUNIT_EXPECT_EQ_MSG(__test, __priv->val, (_val),		\
				    "input: \"%s\"", __str);			\
		KUNIT_EXPECT_EQ_MSG(__test, __priv->val2, (_val2),		\
				    "input: \"%s\"", __str);			\
	} while (0)

#define EXPECT_WRITE_S64(_test, _fmt, _str, _expected) do {			\
		s32 __lo, __hi;							\
										\
		iio_val_s64_decompose((_expected), &__lo, &__hi);		\
		EXPECT_WRITE(_test, _fmt, _str, __lo, __hi);			\
	} while (0)

#define EXPECT_WRITE_ERR(_test, _fmt, _str, _err) do {				\
		struct kunit *__test = (_test);					\
		const char *__str = (_str);					\
		ssize_t __ret;							\
										\
		__ret = iio_test_write(__test, (_fmt), __str);			\
		KUNIT_EXPECT_EQ_MSG(__test, __ret, (ssize_t)(_err),		\
				    "input: \"%s\"", __str);			\
		KUNIT_EXPECT_FALSE_MSG(__test,					\
				       iio_test_write_priv(__test)->called,	\
				       "input: \"%s\"", __str);			\
	} while (0)

static void iio_test_write_int(struct kunit *test)
{
	EXPECT_WRITE(test, IIO_VAL_INT, "0", 0, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "42\n", 42, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "-7", -7, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "+7", 7, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "2147483647", INT_MAX, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "-2147483648", INT_MIN, 0);

	/* hex and octal are still accepted for integers */
	EXPECT_WRITE(test, IIO_VAL_INT, "0x10", 16, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "010", 8, 0);

	/* decimal fallback: fractional digits are rounded, ties to even */
	EXPECT_WRITE(test, IIO_VAL_INT, "1.9", 2, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "-1.9", -2, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "1e3", 1000, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "15e-1", 2, 0);
	EXPECT_WRITE(test, IIO_VAL_INT, "25e-1", 2, 0);

	EXPECT_WRITE_ERR(test, IIO_VAL_INT, "2147483648", -ERANGE);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT, "-2147483649", -ERANGE);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT, "", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT, "abc", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT, "12abc", -EINVAL);
}

static void iio_test_write_int_plus_micro(struct kunit *test)
{
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "0", 0, 0);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "1.5\n", 1, 500000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "-1.5", -1, 500000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "-0.5", 0, -500000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, ".25", 0, 250000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "3.", 3, 0);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "0.000001", 0, 1);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "-0.000001", 0, -1);

	/* digits beyond the precision are rounded, ties to even */
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "1.2345678", 1, 234568);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "0.0000009", 0, 1);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "0.0000005", 0, 0);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "0.0000015", 0, 2);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "-0.0000015", 0, -2);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "0.9999995", 1, 0);

	/* E notation */
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "1.5e3", 1500, 0);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "1e-3", 0, 1000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO, "-25E-1\n", -2, 500000);

	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO, "2147483648", -ERANGE);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO, "", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO, ".", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO, "1.5x", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO, "1.2.3", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO, "0x10", -EINVAL);
}

static void iio_test_write_int_plus_nano(struct kunit *test)
{
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_NANO, "1.5", 1, 500000000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_NANO, "0.000000001", 0, 1);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_NANO, "-0.000000001", 0, -1);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_NANO, "-2.000000001", -2, 1);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_NANO, "1.0000000019", 1, 2);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_NANO, "25e-10", 0, 2);
}

static void iio_test_write_int_plus_micro_db(struct kunit *test)
{
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO_DB, "-3.5 dB\n", -3, 500000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO_DB, "-3.5dB", -3, 500000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO_DB, "2dB", 2, 0);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO_DB, "-0.25 dB", 0, -250000);

	/* the unit suffix is optional */
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO_DB, "1.25", 1, 250000);
	EXPECT_WRITE(test, IIO_VAL_INT_PLUS_MICRO_DB, "1.25\n", 1, 250000);

	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO_DB, "dB", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO_DB, "1.5 db", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO_DB, "2.5 dBm", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO_DB, "7.3dBm", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO_DB, "10 ddB", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_PLUS_MICRO_DB, "1.5 V", -EINVAL);
}

static void iio_test_write_char(struct kunit *test)
{
	EXPECT_WRITE(test, IIO_VAL_CHAR, "x", 'x', 0);
	EXPECT_WRITE(test, IIO_VAL_CHAR, "K\n", 'K', 0);

	EXPECT_WRITE_ERR(test, IIO_VAL_CHAR, "", -EINVAL);
}

static void iio_test_write_int_64(struct kunit *test)
{
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "0", 0);
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "-1", -1);
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "4294967296\n", 4294967296LL);
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "0x100000000", 0x100000000LL);
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "9223372036854775807", S64_MAX);
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "-9223372036854775808", S64_MIN);

	/* decimal fallback */
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "1.9", 2);
	EXPECT_WRITE_S64(test, IIO_VAL_INT_64, "5e9", 5000000000LL);

	EXPECT_WRITE_ERR(test, IIO_VAL_INT_64, "9223372036854775808", -ERANGE);
	EXPECT_WRITE_ERR(test, IIO_VAL_INT_64, "abc", -EINVAL);
}

static void iio_test_write_decimal64(struct kunit *test)
{
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_MILLI, "1.5", 1500);
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_MILLI, "-0.001", -1);
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_MILLI, "0.0009", 1);

	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_MICRO, "1.5e3", 1500000000LL);
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_MICRO, "-0.000001\n", -1);
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_MICRO, "5000", 5000000000LL);

	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_NANO, "1.000000001",
			 1000000001LL);
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_PICO, "1e-12", 1);
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_PICO, "-2.5", -2500000000000LL);
	EXPECT_WRITE_S64(test, IIO_VAL_DECIMAL64_FEMTO, "9223.372036854775807",
			 S64_MAX);

	/* no hex support when a decimal scale is set */
	EXPECT_WRITE_ERR(test, IIO_VAL_DECIMAL64_MICRO, "0x10", -EINVAL);
	EXPECT_WRITE_ERR(test, IIO_VAL_DECIMAL64_FEMTO, "9223.372036854775808",
			 -ERANGE);
	EXPECT_WRITE_ERR(test, IIO_VAL_DECIMAL64_MICRO, "1e20", -ERANGE);
	EXPECT_WRITE_ERR(test, IIO_VAL_DECIMAL64_MICRO, "1.5 Hz", -EINVAL);
}

static void iio_test_write_unsupported_fmt(struct kunit *test)
{
	EXPECT_WRITE_ERR(test, IIO_TEST_UNSUPPORTED_FMT, "1", -EINVAL);
	EXPECT_WRITE_ERR(test, -EBUSY, "1", -EINVAL);
}

static void iio_test_write_no_get_fmt(struct kunit *test)
{
	struct iio_test_write_ctx *ctx = test->priv;

	/* without write_raw_get_fmt() values are parsed as IIO_VAL_INT_PLUS_MICRO */
	ctx->indio_dev->info = &iio_test_write_info_no_fmt;

	EXPECT_WRITE(test, 0, "1.5", 1, 500000);
	EXPECT_WRITE(test, 0, "-0.000001", 0, -1);
	EXPECT_WRITE(test, 0, "1.2345678", 1, 234568);
	EXPECT_WRITE_ERR(test, 0, "0x10", -EINVAL);
}

static void iio_test_write_no_write_raw(struct kunit *test)
{
	struct iio_test_write_ctx *ctx = test->priv;

	ctx->indio_dev->info = &iio_test_write_info_no_write;

	EXPECT_WRITE_ERR(test, IIO_VAL_INT, "1", -EINVAL);
}

static void iio_test_write_raw_error(struct kunit *test)
{
	struct iio_test_write_priv *priv = iio_test_write_priv(test);
	ssize_t ret;

	priv->ret = -EBUSY;
	ret = iio_test_write(test, IIO_VAL_INT, "1");
	KUNIT_EXPECT_EQ(test, ret, (ssize_t)-EBUSY);
	KUNIT_EXPECT_TRUE(test, priv->called);
	KUNIT_EXPECT_EQ(test, priv->val, 1);
}

static struct kunit_case iio_channel_write_test_cases[] = {
	KUNIT_CASE(iio_test_write_int),
	KUNIT_CASE(iio_test_write_int_plus_micro),
	KUNIT_CASE(iio_test_write_int_plus_nano),
	KUNIT_CASE(iio_test_write_int_plus_micro_db),
	KUNIT_CASE(iio_test_write_char),
	KUNIT_CASE(iio_test_write_int_64),
	KUNIT_CASE(iio_test_write_decimal64),
	KUNIT_CASE(iio_test_write_unsupported_fmt),
	KUNIT_CASE(iio_test_write_no_get_fmt),
	KUNIT_CASE(iio_test_write_no_write_raw),
	KUNIT_CASE(iio_test_write_raw_error),
	{ }
};

static struct kunit_suite iio_channel_write_test_suite = {
	.name = "iio-channel-write",
	.init = iio_test_write_init,
	.test_cases = iio_channel_write_test_cases,
};

kunit_test_suite(iio_channel_write_test_suite);

MODULE_AUTHOR("Rodrigo Alencar <rodrigo.alencar@analog.com>");
MODULE_DESCRIPTION("Test IIO channel info write parsing");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
