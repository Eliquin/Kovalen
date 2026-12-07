/*
 * netk_ktest.h - for kernel tests that need the network service (an
 * address from DHCP, a Wi-Fi handshake): KTEST_WITH_NETK runs the test
 * with /bin/netk attached, started for it and stopped after it
 * (net/service.h), so no process is left for the next test.
 */
#ifndef NET_NETK_KTEST_H
#define NET_NETK_KTEST_H

#include "test/ktest.h"
#include "net/service.h"

#define KTEST_WITH_NETK(test_name)                                           \
    static void test_name##_body(struct ktest_context *ktest_ctx);           \
    KTEST(test_name)                                                         \
    {                                                                        \
        int netk_err_ = net_service_test_begin();                            \
        if (netk_err_ < 0)                                                   \
            ktest_fail(ktest_ctx, __FILE__, __LINE__,                        \
                       "the network service (netk) did not start: %d",       \
                       netk_err_);                                           \
        else                                                                 \
            test_name##_body(ktest_ctx);                                     \
        net_service_test_end();                                              \
    }                                                                        \
    static void test_name##_body(__attribute__((unused)) struct ktest_context *ktest_ctx)

#endif
