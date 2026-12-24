/**
 * @brief Exercise SDI12::parseInt() with simulated input. No sensor is required.
 */
#include <limits.h>
#include <SDI12Config.h>
#if (defined(__AVR__) || defined(ARDUINO_ARCH_AVR)) && !defined(SDI12_INTERNAL_PCINT)
#include <EnableInterrupt.h>
#endif
#include <SDI12.h>

class TestInput : public SDI12 {
 public:
  const char* data = "";

  int peek() override {
    return *data ? *data : -1;
  }

  int read() override {
    return *data ? *data++ : -1;
  }
};

TestInput input;
unsigned  failures = 0;

void expectInteger(long expected) {
  const char* start = input.data;
  if (input.parseInt() != expected) {
    Serial.print(F("Unexpected result for "));
    Serial.println(start);
    ++failures;
  }
}

void setup() {
  Serial.begin(115200);
  while (!Serial && millis() < 10000UL) {}
  input.setTimeout(1);
  input.setTimeoutValue(-1234);

  input.data = "-1+65536+9999999-9999999+0";
  expectInteger(-1);
  expectInteger(65536L);
  expectInteger(9999999L);
  expectInteger(-9999999L);
  expectInteger(0);
  expectInteger(-1234);  // No input.

#if LONG_MAX == 2147483647L
  input.data = "+2147483647-2147483648+2147483648-2147483649+42";
  expectInteger(LONG_MAX);
  expectInteger(LONG_MIN);
  expectInteger(-1234);
  expectInteger(-1234);
  expectInteger(42);  // The next sign survives both overflowing fields.
#endif

  Serial.print(F("parseInt failures: "));
  Serial.println(failures);
}

void loop() {}
