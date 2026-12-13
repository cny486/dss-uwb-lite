#ifndef DSS_MODULE_TEST_H
#define DSS_MODULE_TEST_H

/* Hardware-in-the-loop test entry point.  app_main() calls this only when
 * CONFIG_DSS_MODULE_TEST is enabled in menuconfig. */
void module_test_main(void);

#endif
