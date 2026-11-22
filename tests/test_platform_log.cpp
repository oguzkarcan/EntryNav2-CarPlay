// Default log sink timestamp format (monotonic seconds + UTC wall clock), used to correlate
// carplayd service logs with dmesg and /proc/uptime-stamped probe output on the car.

#include <string.h>

#include <string>

#include "carplay/platform/log.hpp"
#include "test_support.hpp"

using carplay::platform::formatLogTimestamp;
using carplay::platform::kLogTimestampMax;

TEST_CASE(timestampFormatsMonotonicAndUtcWall) {
    char buf[kLogTimestampMax];
    // mono 307.400123456 s; wall 2026-11-22T11:36:53.123456Z = 1795347413 s.
    const size_t n = formatLogTimestamp(buf, sizeof(buf), 307400123456LL, 1795347413123456LL);
    CHECK_EQ(std::string("307.400123 2026-11-22T11:36:53.123Z"), std::string(buf));
    CHECK_EQ(strlen(buf), n);
}

TEST_CASE(timestampZeroAndNegativeClampToEpoch) {
    char buf[kLogTimestampMax];
    formatLogTimestamp(buf, sizeof(buf), -5, -7);
    CHECK_EQ(std::string("0.000000 1970-01-01T00:00:00.000Z"), std::string(buf));
}

TEST_CASE(timestampTruncatesToCapacity) {
    char buf[8];
    const size_t n = formatLogTimestamp(buf, sizeof(buf), 1000000000LL, 0);
    CHECK_EQ(static_cast<size_t>(7), n);
    CHECK_EQ(std::string("1.00000"), std::string(buf));
    CHECK_EQ(static_cast<size_t>(0), formatLogTimestamp(NULL, 4, 0, 0));
}

int main() { return test_support::runAll("test_platform_log"); }
