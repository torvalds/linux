/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TESTS_SCRIPTS_H
#define TESTS_SCRIPTS_H

#include "tests.h"

struct test_suite **create_script_test_suites(void);
void free_script_test_suite(struct test_suite *suite);
void free_script_test_suites(struct test_suite **suites);

#endif /* TESTS_SCRIPTS_H */
