#define LANDFALL_TRACKING_TEST 1
#include "test_landfall.c"

int main(void) {
    assert(!setenv("SAVAGEWIND_LANDFALL_PAUSE_ALL", "1", 1));
    check_multithreaded_tracking_lifecycle();
    puts("PASS multithreaded probe tracking lifecycle");
    return 0;
}
