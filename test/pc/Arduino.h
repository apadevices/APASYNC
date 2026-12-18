/**
 * Arduino.h — a tiny fake Arduino core so APASYNC can be built and tested on a PC.
 *
 * Only what APASYNC needs: fixed-width types, millis() and the Print / Stream classes.
 * Time does not run by itself: the tests move it forward by changing fakeMillis.
 */

#ifndef FAKE_ARDUINO_H
#define FAKE_ARDUINO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

// The test program owns the clock. millis() only reads it.
extern uint32_t fakeMillis;
inline unsigned long millis() { return fakeMillis; }

typedef uint8_t byte;
typedef bool    boolean;

// Same shape as the real Arduino Print class (only the write side is needed).
class Print {
public:
    virtual ~Print() {}
    virtual size_t write(uint8_t c) = 0;
    virtual size_t write(const uint8_t* buffer, size_t size) {
        size_t n = 0;
        while (size--) {
            if (write(*buffer++)) n++;
            else break;
        }
        return n;
    }
    size_t write(const char* str) {
        if (str == nullptr) return 0;
        return write(reinterpret_cast<const uint8_t*>(str), strlen(str));
    }
    size_t write(const char* buffer, size_t size) {
        return write(reinterpret_cast<const uint8_t*>(buffer), size);
    }
    virtual int availableForWrite() { return 0; }
    virtual void flush() {}
};

// Same shape as the real Arduino Stream class (only the read side is needed).
class Stream : public Print {
public:
    virtual int available() = 0;
    virtual int read() = 0;
    virtual int peek() = 0;
};

#endif
