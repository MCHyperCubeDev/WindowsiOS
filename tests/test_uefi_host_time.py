import pathlib
import subprocess
import sys


root = pathlib.Path(__file__).resolve().parents[1]
source = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
start = source.index("EFI_STATUS\nEFIAPI\nLibGetTime (")
body_start = source.index("{", start)
depth = 1
end = body_start + 1
while depth:
    depth += (source[end] == "{") - (source[end] == "}")
    end += 1
function = source[start:end]
assert "HostTimeZone" in function
preamble = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
typedef int EFI_STATUS;
typedef uint32_t UINT32;
typedef int32_t INT32;
typedef int16_t INT16;
typedef struct { int Year, Month, Day, Hour, Minute, Second, TimeZone, Daylight; } EFI_TIME;
typedef struct { int Resolution, Accuracy, SetsToZero; } EFI_TIME_CAPABILITIES;
#define EFIAPI
#define OUT
#define EFI_INVALID_PARAMETER 2
#define EFI_SUCCESS 0
#define EFI_UNSPECIFIED_TIMEZONE 2047
#define EFI_TIME_IN_DAYLIGHT 2
#define EFI_ERROR(value) ((value) != 0)
#define SEC_PER_MIN 60
#define SEC_PER_HOUR 3600
#define PL031_COUNTS_PER_SECOND 1
#define PL031_RTC_DR_DATA_REGISTER 0
#define PcdGet32(value) 50
#define FALSE 0
static int mPL031Initialized = 1;
static unsigned mPL031RtcBase;
static int extension = 1, timezone_minutes;
static uint32_t epoch = 1795651200;
static EFI_STATUS InitializePL031(void) { return 0; }
static UINT32 MmioRead32(unsigned address) {
    if (!address) return epoch;
    if (address == 0x20) return extension ? 0x5749544d : 0;
    assert(address == 0x24);
    return (UINT32)timezone_minutes;
}
static void EpochToEfiTime(UINT32 seconds, EFI_TIME *result) {
    time_t timestamp = seconds;
    struct tm calendar;
    assert(gmtime_r(&timestamp, &calendar));
    result->Year = calendar.tm_year + 1900;
    result->Month = calendar.tm_mon + 1;
    result->Day = calendar.tm_mday;
    result->Hour = calendar.tm_hour;
    result->Minute = calendar.tm_min;
    result->Second = calendar.tm_sec;
}
"""
main = r"""
int main(void) {
    const int zones[] = {-720, -480, -420, -210, 0, 345, 480, 840};
    for (unsigned index = 0; index < sizeof zones / sizeof *zones; index++) {
        timezone_minutes = zones[index];
        EFI_TIME actual = {.TimeZone = 480, .Daylight = 2}, expected = {0};
        EFI_TIME_CAPABILITIES capabilities;
        assert(LibGetTime(&actual, &capabilities) == 0);
        EpochToEfiTime(epoch + zones[index] * 60, &expected);
        assert(actual.Year == expected.Year && actual.Month == expected.Month &&
            actual.Day == expected.Day && actual.Hour == expected.Hour &&
            actual.Minute == expected.Minute && actual.Second == expected.Second);
        assert(actual.TimeZone == zones[index] && actual.Daylight == 0);
        assert(capabilities.Resolution == 1);
    }
    assert(LibGetTime(NULL, NULL) == EFI_INVALID_PARAMETER);
    extension = 0;
    EFI_TIME stock = {.TimeZone = EFI_UNSPECIFIED_TIMEZONE, .Daylight = 0};
    assert(!LibGetTime(&stock, NULL) && stock.TimeZone == EFI_UNSPECIFIED_TIMEZONE);
    puts("PASS: actual EDK2 LibGetTime follows host timezone instead of stale firmware settings");
    puts("PASS: negative offsets, midnight/day rollover, fractional zones, DST and stock PL031 fallback");
    return 0;
}
"""
generated = root / "build/host-io/test_uefi_host_time.c"
generated.write_text(preamble + function + main, encoding="utf-8")
binary = generated.with_suffix("")
subprocess.run(["cc", "-std=c11", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror",
                str(generated), "-o", str(binary)], check=True)
subprocess.run([str(binary)], check=True)
