/**
 * settings_mismatch.cpp — build-time check, used by run.sh (not part of the test program).
 *
 * The library is compiled with the default APASYNC_MAX_BLOCKS / APASYNC_RX_BUFFER_SIZE.
 * This "sketch" changes APASYNC_MAX_BLOCKS with a #define before the include, so its
 * idea of the ApaSync object size is different. The header must turn that into a LINK
 * error: undefined reference to `apasync_settings_2_57'.
 *
 * Built with -DSETTINGS_SAME it keeps the defaults and must link fine (control build).
 */

#ifndef SETTINGS_SAME
#define APASYNC_MAX_BLOCKS 2
#endif
#include <APASYNC.h>

uint32_t fakeMillis = 0;

// A do-nothing serial port.
class NullPort : public Stream {
public:
    using Print::write;
    size_t write(uint8_t) override { return 1; }
    int available() override { return 0; }
    int read() override { return -1; }
    int peek() override { return -1; }
};

int main() {
    NullPort port;
    ApaSync apaLink(port);
    apaLink.begin(1);
    apaLink.update();
    return 0;
}
