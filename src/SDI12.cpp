/**
 * @file SDI12.cpp
 * @copyright Stroud Water Research Center
 * @license This library is published under the BSD-3 license.
 * @date August 2013
 * @author Kevin M.Smith <SDI12@ethosengineering.org>
 *
 * @brief This file implements the main class for the SDI-12 implementation.
 */


#include <limits.h>
#include "SDI12.h"          // Header file for this library
#include "SDI12Protocol.h"  // Shared SDI-12 protocol timing limits

#if (defined(__AVR__) || defined(ARDUINO_ARCH_AVR)) && !defined(SDI12_INTERNAL_PCINT)
// Declare the EnableInterrupt API without defining its implementation or interrupt
// vectors in this object file.
#define LIBCALL_ENABLEINTERRUPT
#include <EnableInterrupt.h>
#undef LIBCALL_ENABLEINTERRUPT
#endif

#if defined __AVR__
#include <avr/interrupt.h>  // interrupt handling
#include <util/parity.h>    // optimized parity bit handling
#endif

namespace {
// Convert microseconds to timer ticks, rounding upward.
constexpr uint32_t microsecondsToTicksCeil(uint32_t microseconds,
                                           uint32_t ticksPerSecond) {
  return static_cast<uint32_t>(
    (static_cast<uint64_t>(microseconds) * ticksPerSecond + 999999ULL) / 1000000ULL);
}

// Calculate the real number of timer ticks needed for the minimum break and marking
// durations based on the actual timer and the protocol values
// NOTE: This will be done by the compiler at compile time.
enum : uint32_t {
  kMinimumBreakTicks =
    microsecondsToTicksCeil(SDI12Timing::kBreakMinMicros, TICKS_PER_SECOND),
  kMinimumMarkingTicks = microsecondsToTicksCeil(
    SDI12Timing::kPreCharacterMarkingMinMicros, TICKS_PER_SECOND)
};
}  // namespace

/* ================  Set static constants ===========================================*/

// Pointer to active SDI12 object
SDI12* SDI12::_activeObject = nullptr;
// Timer functions
SDI12Timer SDI12::sdi12timer;

/* ================ Buffer Setup ====================================================*/
uint8_t          SDI12::_rxBuffer[SDI12_BUFFER_SIZE];  // The Rx buffer
volatile uint8_t SDI12::_rxBufferTail   = 0;           // index of buff tail
volatile uint8_t SDI12::_rxBufferHead   = 0;           // index of buff head
volatile bool    SDI12::_bufferOverflow = false;  // whether the buffer has overflowed

/* ================ Reading from the SDI-12 Buffer ==================================*/

// reveals the number of characters available in the buffer
int SDI12::available() {
  if (_bufferOverflow) return -1;
  return (_rxBufferTail + SDI12_BUFFER_SIZE - _rxBufferHead) % SDI12_BUFFER_SIZE;
}

// reveals the next character in the buffer without consuming
int SDI12::peek(bool use_parity) {
  if (_rxBufferHead == _rxBufferTail) return -1;  // Empty buffer? If yes, -1

  int c = _rxBuffer[_rxBufferHead];  // check the next value in the buffer
  if (!use_parity) return c;  // if we're not using parity, just return the character

  uint8_t rxParity = bitRead(c, 7);  // pull out the parity bit
  // Calculate the parity bit from character w/o parity
  // Throw away the parity bit (and with 0b01111111=0x7F)
  uint8_t checkParity = parity_even_bit(c & 0x7F);
  // if parity passes, return the value without parity
  if (rxParity == checkParity) { return _rxBuffer[_rxBufferHead] & 0x7F; }
  return -1;  // If parity failed, return -1
}

// reveals the next character in the buffer without consuming
int SDI12::peek() {
  return peek(true);
}

// Peek at byte from Rx buffer without consuming it.
int SDI12::peekBinary() {
  return peek(false);
}

// a public function that clears the buffer contents and resets the status of the buffer
// overflow.
void SDI12::clearBuffer() {
  _rxBufferHead   = 0;
  _rxBufferTail   = 0;
  _bufferOverflow = false;
}

// reads in the next character from the buffer (and moves the index ahead)
int SDI12::read(bool use_parity) {
  _bufferOverflow = false;                        // Reading makes room in the buffer
  if (_rxBufferHead == _rxBufferTail) return -1;  // Empty buffer? If yes, -1
  int nextChar = peek(use_parity);                // Otherwise, grab char at head
  // ^^ Use peek to grab the character, because it already checks parity
  _rxBufferHead = (_rxBufferHead + 1) % SDI12_BUFFER_SIZE;  // increment head
  return nextChar;
}

// Read a character (without parity) from buffer and move index ahead
int SDI12::read() {
  return read(true);
}

// Read a byte (including 8th bit) from buffer and move index ahead
int SDI12::readBinary() {
  return read(false);
}

// Read up to given number of bytes (including 8th bit) from buffer before timeout and
// move index ahead
size_t SDI12::readBinary(char* output, size_t length) {
  size_t count = 0;
  while (count < length) {
    int c = timedReadBinary();
    if (c < 0) break;
    *output++ = (char)c;
    count++;
  }
  return count;
}

// Read a byte data (includes 8th bit) before timeout from buffer and move index ahead
int SDI12::timedReadBinary(void) {
  int c;
  _startMillis = millis();
  do {
    c = readBinary();
    if (c >= 0) return c;
  } while (millis() - _startMillis < _timeout);
  return -1;  // -1 indicates timeout
}

// these functions HIDE the stream equivalents to return a custom timeout value
// This peekNextDigit function is almost identical to the Stream version, but it accepts
// a "+" as the start of a digit and doesn't support any look ahead.
int SDI12::peekNextDigit(LookaheadMode, bool detectDecimal) {
  int c;
  c = timedPeek();

  if (c < 0 || c == '-' || c == '+' || (c >= '0' && c <= '9') ||
      (detectDecimal && c == '.')) {
    return c;
  }
  return -1;  // Fail code
}

long SDI12::parseInt(LookaheadMode, char) {
  int c = peekNextDigit(SKIP_NONE, false);
  if (c < 0) return TIMEOUT;

  const bool          isNegative = c == '-';
  const unsigned long limit      = isNegative ? LONG_MAX + 1UL : LONG_MAX;
  unsigned long       value      = 0;
  bool                overflow   = false;

  do {
    if (c >= '0' && c <= '9' && !overflow) {
      const unsigned long digit = c - '0';
      if (value > (limit - digit) / 10UL) {
        overflow = true;  // Consume the remaining digits, leaving the next sign.
      } else {
        value = value * 10UL + digit;
      }
    }
    read();
    c = timedPeek();
  } while (c >= '0' && c <= '9');

  if (overflow) return TIMEOUT;
  if (isNegative && value == limit) return LONG_MIN;
  return isNegative ? -static_cast<long>(value) : static_cast<long>(value);
}

// the same as parseInt but returns a floating point value
float SDI12::parseFloat(LookaheadMode, char) {
  bool  isNegative = false;
  bool  isFraction = false;
  long  value      = 0;
  int   c;
  float fraction = 1.0;

  c = peekNextDigit(SKIP_NONE, true);
  if (c < 0)
    return TIMEOUT;  // TIMEOUT value returned if peek gives a -1 (indicating timeout)

  do {
    if (c == '+') {  // ignore an initial '+'
    } else if (c == '-') {
      isNegative = true;
    } else if (c == '.') {
      isFraction = true;
    } else if (c >= '0' && c <= '9') {  // is c a digit?
      value = value * 10 + c - '0';
      if (isFraction) fraction *= 0.1;
    }
    read();  // consume the character we got with peek
    c = timedPeek();
  } while ((c >= '0' && c <= '9') || (c == '.' && !isFraction));

  if (isNegative) value = -value;
  if (isFraction)
    return value * fraction;
  else
    return value;
}

/* ================ Constructor, Destructor, begin(), end(), and timeout ============*/
void SDI12::resetEdgeState(bool listening, sdi12timer_t timerTime, uint8_t pinLevel) {
  _lineObserver.intervalStart         = timerTime;
  _lineObserver.level                 = pinLevel;
  _lineObserver.valid                 = listening;
  _lineObserver.breakMinimumReached   = false;
  _lineObserver.markingMinimumReached = false;
  _decoder.previousEdge               = timerTime;
  _decoder.bitCount                   = WAITING_FOR_START_BIT;
  _decoder.mask                       = 0;
  _decoder.value                      = 0;
  _previousCharacter                  = 0;
}

void ISR_MEM_ACCESS SDI12::publishEvent(volatile uint8_t& flags, uint8_t event) {
  // ISR publication is inherently serialized. Recorder or sensor application callers
  // disable interrupts around this byte update and their event read-clear pair.
  flags |= event;
}

uint8_t SDI12::takeEvents(volatile uint8_t& flags) {
#if defined(__AVR__)
  const uint8_t savedStatus = SREG;
  cli();
  const uint8_t events = flags;
  flags                = 0;
  SREG                 = savedStatus;
#else
  noInterrupts();
  const uint8_t events = flags;
  flags                = 0;
  interrupts();
#endif
  return events;
}

// Constructor
SDI12::SDI12() {
  // SDI-12 protocol says sensors must respond within 15 milliseconds
  // We'll bump that up to 150, just for good measure, but we don't want to
  // wait the whole stream default of 1s for a response.
  setTimeout(150);
  // Because SDI-12 is mostly used for environmental sensors, we want to be able
  // to distinguish between the '0' that parseInt and parseFloat usually return
  // on timeouts and a real measured 0 value.  So we force the timeout response
  // to be -9999, which is not a common value for most variables measured by
  // in-site environmental sensors.
  setTimeoutValue(-9999);
}

SDI12::SDI12(int8_t dataPin) {
  setDataPin(dataPin);
  // SDI-12 protocol says sensors must respond within 15 milliseconds
  // We'll bump that up to 150, just for good measure, but we don't want to
  // wait the whole stream default of 1s for a response.
  setTimeout(150);
  // Because SDI-12 is mostly used for environmental sensors, we want to be able
  // to distinguish between the '0' that parseInt and parseFloat usually return
  // on timeouts and a real measured 0 value.  So we force the timeout response
  // to be -9999, which is not a common value for most variables measured by
  // in-site environmental sensors.
  setTimeoutValue(-9999);
}

// Destructor
SDI12::~SDI12() {
  end();
}

// Begin
void SDI12::begin() {
#if defined(ESP32) || defined(ESP8266)
  // Add and remove a fake interrupt to avoid errors with gpio_install_isr_service
  attachInterrupt(digitalPinToInterrupt(_dataPin), nullptr, CHANGE);
  detachInterrupt(digitalPinToInterrupt(_dataPin));
#endif
  // setLineState(SDI12_HOLDING);
  setActive();
  // Set up the prescaler as needed for timers
  // This function is defined in SDI12_boards.h
  sdi12timer.configSDI12TimerPrescale();
}

void SDI12::begin(int8_t dataPin) {
  setDataPin(dataPin);
  begin();
}

// End
void SDI12::end() {
  setLineState(SDI12_DISABLED);
  if (isActive()) { _activeObject = nullptr; }
  // Set the timer prescalers back to original values
  sdi12timer.resetSDI12TimerPrescale();
}

// Get the timeout return
int16_t SDI12::getTimeoutValue(void) {
  return TIMEOUT;
}

// Set the timeout return
void SDI12::setTimeoutValue(int16_t value) {
  TIMEOUT = value;
}

// Set the data pin for the SDI-12 instance
void SDI12::setDataPin(int8_t dataPin) {
  _dataPin = dataPin;
}

// Return the data pin for the SDI-12 instance
int8_t SDI12::getDataPin() {
  return _dataPin;
}

/* ================ Using more than one SDI-12 object ===============================*/
// a method for setting the current object as the active object
bool SDI12::setActive() {
  if (_activeObject != this) {
    setLineState(SDI12_HOLDING);
    _activeObject = this;
    return true;
  }
  return false;
}

// a method for checking if this object is the active object
bool SDI12::isActive() {
  return this == _activeObject;
}

/* ================ Data Line States ================================================*/
// Processor specific parity and interrupts
#if !defined(__AVR__)
// Added MJB: parity function to replace the one specific for AVR from util/parity.h
// http://graphics.stanford.edu/~seander/bithacks.html#ParityNaive
uint8_t SDI12::parity_even_bit(uint8_t v) {
  uint8_t parity = 0;
  while (v) {
    parity = !parity;
    v      = v & (v - 1);
  }
  return parity;
}
#endif

// a helper function to switch pin interrupts on or off
void SDI12::setPinInterrupts(bool enable) {
  // If we're using this library on an AVR board without the Enable Interrupts
  // dependency
#if (defined(__AVR__) || defined(ARDUINO_ARCH_AVR)) && defined(SDI12_INTERNAL_PCINT)
  if (enable) {
    // Enable interrupts on the register with the pin of interest
    *digitalPinToPCICR(_dataPin) |= (1 << digitalPinToPCICRbit(_dataPin));
    // Enable interrupts on the specific pin of interest
    // The interrupt function is actually attached to the interrupt way down in
    // section 7.5
    *digitalPinToPCMSK(_dataPin) |= (1 << digitalPinToPCMSKbit(_dataPin));
  } else {
    // Disable interrupts on the specific pin of interest
    *digitalPinToPCMSK(_dataPin) &= ~(1 << digitalPinToPCMSKbit(_dataPin));
    if (!*digitalPinToPCMSK(_dataPin)) {
      // If there are no other pins on the register left with enabled interrupts,
      // disable the whole register
      *digitalPinToPCICR(_dataPin) &= ~(1 << digitalPinToPCICRbit(_dataPin));
    }
    // We don't detach the function from the interrupt for AVR processors
  }
  // if using AVR with external interrupts, do nothing
#elif defined(__AVR__)
  // Use the enableInterrupt function to attach the interrupt to the pin
  // For AVR boards, this is defined in the EnableInterrupt library
  // For other boards, this is defined in SDI12.h as a rename for attachInterrupt
  if (enable) {
    enableInterrupt(_dataPin, handleInterrupt, CHANGE);
  }
  // Use the disableInterrupt function to detach the interrupt function from the pin
  // For AVR boards, this is defined in the EnableInterrupt library
  // For other boards, this is defined in SDI12.h as a rename for detachInterrupt
  else {
    disableInterrupt(_dataPin);
  }
// For the particle, or other boards without the digitalPinToInterrupt define, use bare
// attachInterrupt and detachInterrupt functions
#elif defined(PARTICLE) || !defined(digitalPinToInterrupt)
  // Merely need to attach the interrupt function to the pin
  if (enable) {
    attachInterrupt(_dataPin, handleInterrupt, CHANGE);
  }
  // Merely need to detach the interrupt function from the pin
  else {
    detachInterrupt(_dataPin);
  }
// for other boards (SAMD/Espressif/??) use attachInterrupt and detachInterrupt
// functions with digitalPinToInterrupt
#else
  // Merely need to attach the interrupt function to the pin
  if (enable) {
    attachInterrupt(digitalPinToInterrupt(_dataPin), handleInterrupt, CHANGE);
  }
  // Merely need to detach the interrupt function from the pin
  else {
    detachInterrupt(digitalPinToInterrupt(_dataPin));
  }
#endif
}

// sets the state of the SDI-12 object.
// NOTE: For AVR boards, pinMode(INPUT) turns off the pull-up resistor and
// pinMode(INPUT_PULLUP) turns it on.
// For other boards, pinMode(INPUT) changes the pin to input *without changing* the
// pull-up or pull-down configuration.
// To disable both resistors on these other boards, we need to do a digitalWrite(pin,
// LOW) after pinMode(INPUT).
void SDI12::setLineState(SDI12_LINE_STATE state) {
  _lineState = state;
  switch (state) {
    case SDI12_HOLDING:
      {
        setPinInterrupts(false);        // Interrupts disabled on data pin
        resetEdgeState(false, 0, LOW);  // Recorded receive edges are no longer valid
        pinMode(_dataPin, INPUT);       // Set to input so we can control the resistors
        digitalWrite(_dataPin, LOW);    // When set to input, this turns off the pull-up
        pinMode(_dataPin, OUTPUT);      // Pin mode = output
        digitalWrite(_dataPin, LOW);    // Pin state = low - marking
        break;
      }
    case SDI12_TRANSMITTING:
      {
        setPinInterrupts(false);        // Interrupts disabled on data pin
        resetEdgeState(false, 0, LOW);  // Recorded receive edges are no longer valid
        pinMode(_dataPin, INPUT);       // Set to input so we can control the resistors
        digitalWrite(_dataPin, LOW);    // When set to input, this turns off the pull-up
        pinMode(_dataPin, OUTPUT);      // Pin mode = output
        break;
      }
    case SDI12_LISTENING:
      {
        setPinInterrupts(false);      // Reinitialize before accepting another edge
        pinMode(_dataPin, INPUT);     // Set to input so we can control the resistors
        digitalWrite(_dataPin, LOW);  // When set to input, this turns off the pull-up
        interrupts();                 // Enable general interrupts
        const uint8_t      pinLevel  = digitalRead(_dataPin);
        const sdi12timer_t timerTime = READTIME;
        resetEdgeState(true, timerTime, pinLevel);
        setPinInterrupts(true);  // Enable Rx interrupts on data pin
        break;
      }
    default:  // SDI12_DISABLED
      {
        setPinInterrupts(false);        // Interrupts disabled on data pin
        resetEdgeState(false, 0, LOW);  // Recorded receive edges are no longer valid
        pinMode(_dataPin, INPUT);       // Set to input so we can control the resistors
        digitalWrite(_dataPin, LOW);    // When set to input, this turns off the pull-up
        break;
      }
  }
}

// forces a SDI12_HOLDING state.
void SDI12::forceHold() {
  setLineState(SDI12_HOLDING);
}

// forces a SDI12_LISTENING state.
void SDI12::forceListen() {
  setLineState(SDI12_LISTENING);
}

void SDI12::startBreak() {
  if (_lineState != SDI12_TRANSMITTING) { setLineState(SDI12_TRANSMITTING); }
  digitalWrite(_dataPin, HIGH);
}

void SDI12::startMarking() {
  if (_lineState != SDI12_TRANSMITTING) { setLineState(SDI12_TRANSMITTING); }
  digitalWrite(_dataPin, LOW);
}

uint8_t SDI12::takeLineEvents() {
  return takeEvents(_lineEventFlags);
}

uint8_t SDI12::takeReceiveEvents() {
  return takeEvents(_receiveEventFlags);
}

void SDI12::serviceLineConditions() {
  // turn off interrupts while we check the line conditions
#if defined(__AVR__)
  const uint8_t savedStatus = SREG;
  cli();
#else
  noInterrupts();
#endif

  if (_lineState == SDI12_LISTENING && _lineObserver.valid) {
    const uint8_t      pinLevel  = digitalRead(_dataPin);
    const sdi12timer_t timerTime = READTIME;

    // Only act if the current pin level matches the observer's last known level.
    // If an edge became pending while interrupts were disabled, leave it for the ISR.
    if (pinLevel == _lineObserver.level) {
      const uint32_t elapsedTicks = static_cast<uint32_t>(
        SDI12Timer::timerDelta(timerTime, _lineObserver.intervalStart));

      // NOTE: We're checkout outside of the ISR. This pin levels here do not mean the
      // line just became high or low; it's just the line's current level

      // HIGH = break (spacing)
      // if the line is currently high, check if the break minimum has been reached
      if (pinLevel == HIGH &&
          (_lineObserver.breakMinimumReached || elapsedTicks >= kMinimumBreakTicks)) {
        // since we're now past the break minimum, set the breakMinimumReached flag if
        // it wasn't already set
        if (!_lineObserver.breakMinimumReached) {
          _lineObserver.breakMinimumReached = true;
          publishEvent(_lineEventFlags, SDI12_LINE_EVENT_BREAK_THRESHOLD_REACHED);
        }
        // LOW = marking
        // if the line is currently low, check if the marking minimum has been reached
      } else if (pinLevel == LOW &&
                 (_lineObserver.markingMinimumReached ||
                  elapsedTicks >= kMinimumMarkingTicks)) {
        // since we're now past the marking minimum, set the markingMinimumReached flag
        // if it wasn't already set
        if (!_lineObserver.markingMinimumReached) {
          _lineObserver.markingMinimumReached = true;
          publishEvent(_lineEventFlags, SDI12_LINE_EVENT_MARKING_THRESHOLD_REACHED);
        }
      }
    }
  }

  // turn the interrupts back on
#if defined(__AVR__)
  SREG = savedStatus;
#else
  interrupts();
#endif
}

/* ================ Waking Up and Talking To Sensors ================================*/
// this function wakes up the entire sensor bus by sending a 12ms break followed by 8.33
// ms of marking
void SDI12::wakeSensors(int8_t extraWakeTime) {
  startBreak();
  // Universal interrupts can be on while the break and marking happen because
  // timings for break and from the recorder are not critical.
  // Interrupts on the pin are disabled for the entire transmitting state
  delayMicroseconds(
    SDI12_LINE_BREAK_MICROS);  // Required break of 12 milliseconds (12,000 µs)
  if (extraWakeTime > 0) {     // allow the sensors to wake, iff specified
    delay(static_cast<unsigned long>(extraWakeTime));
  }
  startMarking();
  delayMicroseconds(
    SDI12_LINE_MARK_MICROS);  // Required marking of 8.33 milliseconds(8,333 µs)
}

// this function writes a single character (7E1) out on the data line
size_t SDI12::writeChar(uint8_t outChar, bool use_parity) {
  // The bit number we're currently writing. Starts at 0 (first bit is start bit).
  uint8_t currentTxBitNum = 0;
  // The value of the bit we're currently writing. Starts at 1 (start bit is HIGH using
  // inverse parity).
  uint8_t bitValue = 1;

  // The tolerance on all SDI-12 commands is 0.40ms = 400µs. But... that's for between
  // commands, and we don't know how accurate all sensors are, so we probably don't want
  // to be off by more than 1/10 of that between bits.

  // Let's assume an interrupt routine can take up 1000 clock cycles. I don't know if
  // that's reasonable, but per
  // https://forum.arduino.cc/t/how-many-clock-cycles-does-digitalread-write-take/467153
  // a single digitalWrite function takes up 50 clock cycles so 20x that seems like a
  // safe buffer. Our own SDI-12 receive ISR takes up roughly 617 clock cycles on a
  // Mayfly. [Calculated using a modified version of
  // https://github.com/SRGDamia1/avrcycles.] For the a 1000 clock cycle interrupt
  // to not shift timing by more than 400µs the clock must have more than 40,000,000
  // cycles in one second (40MHz). For any board slower than 40MHz, we'll, disable _ALL_
  // interrupts during sending so timing can't be shifted. For faster boards, we
  // can probably safely leave interrupts on. Disabling interrupts can screw up build-in
  // functions like micros(), millis() and any real-time clocks, so we don't want to
  // disable them if we don't really have to.

#if F_CPU < 48000000UL || defined(SDI12_TX_DISABLE_INTERRUPTS)
  noInterrupts();  // _ALL_ interrupts disabled
#endif

  sdi12timer_t t0 = READTIME;  // bit start time

  // immediately get going on the start bit
  // this gives us 833µs to calculate parity and position of last high bit
  digitalWrite(_dataPin, HIGH);
  currentTxBitNum++;

  // Calculate parity, while writing the start bit
  // This takes about 24 clock cycles on an AVR board (at 8MHz, that's 3µsec)
  if (use_parity) {
    uint8_t parityBit = parity_even_bit(outChar);  // Calculate the parity bit
    outChar |= (parityBit << 7);  // Add parity bit to the outgoing character
  }

  // Calculate the position of the last bit that is a 0/HIGH (ie, HIGH, not marking)
  // That bit will be the last time-critical bit.  All bits after that can be
  // sent with interrupts enabled.
  // This calculation should also finish while writing the start bit
  // This takes at least 10+13 clock cycles, and up to 10+(13*9)= 127 clock cycles (at
  // 8MHz, that's 15.875 µsec)

  // The position of the last bit that could be a 0 (ie, HIGH, spacing, not marking)
  // Because the stop bit is always 1 (LOW, marking), the last possible high bit is 9.
  // This is adjusted down from 9 to the real value below.
  uint8_t lastHighBit = 9;
  // A mask with a 1 at the highest bit (0b10000000)
  uint8_t msbMask = 0x80;
  // Shift the mask with the character to calculate the true last high bit
  while (msbMask & outChar) {
    lastHighBit--;
    msbMask >>= 1;
  }

  // Hold the line for the rest of the start bit duration
  // We've used up roughly 150 clock cycles messing with parity, but a bit is 833µs, so
  // we've got time.

  while (SDI12Timer::timerDelta(READTIME, t0) <
         static_cast<sdi12timer_t>(TICKS_PER_BIT)) {}
  t0 = READTIME;  // advance start time

  // repeat for all data bits until the last bit different from marking
  while (currentTxBitNum++ < lastHighBit) {
    bitValue = outChar & 0x01;  // get next bit in the character to send
    if (bitValue) {
      digitalWrite(_dataPin, LOW);  // set the pin state to LOW for 1's
    } else {
      digitalWrite(_dataPin, HIGH);  // set the pin state to HIGH for 0's
    }
    // Hold the line for this bit duration
    while (SDI12Timer::timerDelta(READTIME, t0) <
           static_cast<sdi12timer_t>(TICKS_PER_BIT)) {}
    t0 = READTIME;  // advance start time

    outChar = outChar >> 1;  // shift character to expose the following bit
  }

  // Set the line low for the all remaining 1's and the stop bit
  digitalWrite(_dataPin, LOW);

#if F_CPU < 48000000UL || defined(SDI12_TX_DISABLE_INTERRUPTS)
  interrupts();  // Re-enable universal interrupts as soon as critical timing is past
#endif

  // Hold the line low until the end of the 10th bit
  sdi12timer_t bitTimeRemaining = static_cast<sdi12timer_t>(TICKS_PER_BIT) *
    (10 - lastHighBit);
  while (SDI12Timer::timerDelta(READTIME, t0) < bitTimeRemaining) {}

  return 1;  // return the number of characters written - just one
}

// The typical write functionality for a stream object
// This allows you to use the stream print functions to send commands out on
// the SDI-12, line, but it will not wake the sensors in advance of the command.
size_t SDI12::write(uint8_t byte) {
  setLineState(SDI12_TRANSMITTING);
  writeChar(byte, true);          // write the character/byte
  setLineState(SDI12_LISTENING);  // listen for reply
  return 1;                       // 1 character sent
}

// write multiple characters, only setting to transmitting and listening at the start
// and end
size_t SDI12::write(const uint8_t* buffer, size_t size) {
  setLineState(SDI12_TRANSMITTING);
  size_t n = 0;
  while (size--) {
    n += writeChar(*buffer++, true);  // write the character/byte
  }
  setLineState(SDI12_LISTENING);  // listen for reply
  return n;
}

// this function sends out the characters of the String cmd, one by one
void SDI12::sendCommand(String& cmd, int8_t extraWakeTime) {
  sendCommand(cmd.c_str(), extraWakeTime);
}

void SDI12::sendCommand(const char* cmd, int8_t extraWakeTime) {
  wakeSensors(extraWakeTime);  // wake up sensors
  for (int unsigned i = 0; i < strlen(cmd); i++) {
    writeChar(cmd[i], true);  // write each character
  }
  setLineState(SDI12_LISTENING);  // listen for reply
}

void SDI12::sendCommand(FlashString cmd, int8_t extraWakeTime) {
  wakeSensors(extraWakeTime);  // wake up sensors
  for (int unsigned i = 0; i < strlen_P((PGM_P)cmd); i++) {
    // write each character
    writeChar(static_cast<char>(pgm_read_byte((const char*)cmd + i)), true);
  }
  setLineState(SDI12_LISTENING);  // listen for reply
}

// This function sets up for a response to a separate data recorder by sending out a
// marking and then sending out the characters of resp one by one (for slave-side use,
// that is, when the Arduino itself is acting as an SDI-12 device rather than a
// recorder).
void SDI12::sendResponse(String& resp, bool addCRC) {
  sendResponse(resp.c_str(), addCRC);
}

void SDI12::sendResponse(const char* resp, bool addCRC) {
  setLineState(SDI12_TRANSMITTING);           // Get ready to send data to the recorder
  digitalWrite(_dataPin, LOW);                // marking is LOW
  delayMicroseconds(SDI12_LINE_MARK_MICROS);  // 8.33 ms marking before response
  for (int unsigned i = 0; i < strlen(resp); i++) {
    writeChar(resp[i], true);  // write each character
  }
  // tack on the CRC if requested
  if (addCRC) {
    String crc = crcToString(calculateCRC(resp));
    for (int unsigned i = 0; i < 3; i++) {
      writeChar(crc[i], true);  // write each character
    }
  }
  setLineState(SDI12_LISTENING);  // return to listening state
}

void SDI12::sendResponse(FlashString resp, bool addCRC) {
  setLineState(SDI12_TRANSMITTING);           // Get ready to send data to the recorder
  digitalWrite(_dataPin, LOW);                // marking is LOW
  delayMicroseconds(SDI12_LINE_MARK_MICROS);  // 8.33 ms marking before response
  for (int unsigned i = 0; i < strlen_P((PGM_P)resp); i++) {
    // write each character
    writeChar(static_cast<char>(pgm_read_byte((const char*)resp + i)), true);
  }
  // tack on the CRC if requested
  if (addCRC) {
    String crc = crcToString(calculateCRC(resp));
    for (int unsigned i = 0; i < 3; i++) {
      writeChar(crc[i], true);  // write each character
    }
  }
  setLineState(SDI12_LISTENING);  // return to listening state
}

uint16_t SDI12::calculateCRC(String& resp) {
  return calculateCRC(resp.c_str());
}

uint16_t SDI12::calculateCRC(const char* resp) {
  uint16_t crc = 0;

  for (size_t i = 0; i < strlen(resp); i++) {
    crc ^= static_cast<uint16_t>(
      resp[i]);  // Set the CRC equal to the exclusive OR of the character and itself
    for (int j = 0; j < 8; j++) {  // count = 1 to 8
      if (crc & 0x0001) {          // if the least significant bit of the CRC is one
        crc >>= 1;                 // right shift the CRC one bit
        crc ^= SDI12_CRC_POLY;     // XOR the shifted CRC with the protocol polynomial
      } else {
        crc >>= 1;  // right shift the CRC one bit
      }
    }
  }
  return crc;
}

uint16_t SDI12::calculateCRC(FlashString resp) {
  uint16_t crc = 0;
  char     response_char;

  for (size_t i = 0; i < strlen_P((PGM_P)resp); i++) {
    response_char = (char)pgm_read_byte((const char*)resp + i);
    crc ^= static_cast<uint16_t>(response_char);  // Set the CRC equal to the exclusive
                                                  // OR of the character and itself
    for (int j = 0; j < 8; j++) {                 // count = 1 to 8
      if (crc & 0x0001) {       // if the least significant bit of the CRC is one
        crc >>= 1;              // right shift the CRC one bit
        crc ^= SDI12_CRC_POLY;  // XOR the shifted CRC with the protocol polynomial
      } else {
        crc >>= 1;  // right shift the CRC one bit
      }
    }
  }
  return crc;
}

String SDI12::crcToString(uint16_t crc) {
  char crcStr[3] = {0};
  crcStr[0]      = (char)(0x0040 | (crc >> 12));
  crcStr[1]      = (char)(0x0040 | ((crc >> 6) & 0x003F));
  crcStr[2]      = (char)(0x0040 | (crc & 0x003F));
  return (String(crcStr[0]) + String(crcStr[1]) + String(crcStr[2]));
}

bool SDI12::verifyCRC(String& respWithCRC) {
  // trim trailing \r and \n (<CR> and <LF>)
  respWithCRC.trim();
  uint16_t nChar =
    respWithCRC.length();  // number of characters without  (readable string composed of
                           // sensor address, values separated by + and -) and the 3
                           // characters of the CRC
  String recCRC    = "";   // the CRC portion of the response
  String recString = "";   // the data portion of the response

  // extract the data portion of the string
  for (uint16_t i = 0; i < (nChar - 3); i++) recString += respWithCRC[i];

  // extract the last 3 characters that are the CRC from the full response string
  for (uint16_t i = (nChar - 3); i < nChar; i++) recCRC += respWithCRC[i];

  // calculate the CRC for the data portion
  String calcCRC = crcToString(calculateCRC(recString));

  if (recCRC == calcCRC) {
    return true;
  } else {
    return false;
  }
}

/* ================ Interrupt Service Routine =======================================*/

// Passes off responsibility for the interrupt to the active object.
void ISR_MEM_ACCESS SDI12::handleInterrupt() {
  if (_activeObject) { _activeObject->receiveISR(); }
}

// Creates a blank slate of bits for an incoming character
void ISR_MEM_ACCESS SDI12::startChar() {
  _decoder.bitCount = 0x00;  // 0b00000000, got a start bit
  _decoder.mask     = 0x01;  // 0b00000001, bit mask, lsb first
  _decoder.value    = 0x00;  // 0b00000000, RX character to be, a blank slate
}  // startChar

// Compatibility ISR callback; subclasses that override it retain the existing hook.
void ISR_MEM_ACCESS SDI12::receiveISR() {
  routeEdge();
}

// Classify the interval that ended at this physical edge.
// This is a helper called by the ISR.
uint8_t ISR_MEM_ACCESS SDI12::observeLineEdge(sdi12timer_t timerTime,
                                              uint8_t      pinLevel) {
  // If we haven't seen a valid interval yet, initialize the observer with the current
  // time and pin level and then quit
  if (!_lineObserver.valid) {
    _lineObserver.intervalStart = timerTime;
    _lineObserver.level         = pinLevel;
    _lineObserver.valid         = true;
    return SDI12_LINE_EVENT_NONE;
  }

  // if the line observer was valid but the pin level hasn't changed, there's no event
  // to report
  if (pinLevel == _lineObserver.level) { return SDI12_LINE_EVENT_NONE; }

  // check how long it's been since the last interrupt
  const uint32_t elapsedTicks = static_cast<uint32_t>(
    SDI12Timer::timerDelta(timerTime, _lineObserver.intervalStart));

  // On the deferred 8 MHz, 8-bit Timer2 configuration these minimums exceed one
  // counter cycle and therefore cannot be recognized here. Other supported timers span
  // both thresholds; latching intervals with no ending edge from recorder or sensor
  // application code belongs to the next phase.

  // create a new event flag container for this edge
  uint8_t events = SDI12_LINE_EVENT_NONE;
  // If the previous level (from the observer) was HIGH, we're looking at a falling
  // edge; otherwise, it's a rising edge.
  if (_lineObserver.level == HIGH) {
    // The falling edge ends a HIGH/spacing interval and begins marking.
    _lineObserver.breakMinimumReached = _lineObserver.breakMinimumReached ||
      elapsedTicks >= kMinimumBreakTicks;
    if (_lineObserver.breakMinimumReached) {
      events |= SDI12_LINE_EVENT_BREAK_COMPLETED;
    }
  } else {
    // The rising edge ends a LOW/marking interval and may also be a start bit.
    _lineObserver.markingMinimumReached = _lineObserver.markingMinimumReached ||
      elapsedTicks >= kMinimumMarkingTicks;
    if (_lineObserver.markingMinimumReached) {
      events |= SDI12_LINE_EVENT_MARKING_COMPLETED;
    }
  }

  _lineObserver.intervalStart         = timerTime;
  _lineObserver.level                 = pinLevel;
  _lineObserver.breakMinimumReached   = false;
  _lineObserver.markingMinimumReached = false;
  if (events != SDI12_LINE_EVENT_NONE) { publishEvent(_lineEventFlags, events); }
  return events;
}

// This ISR:
//   - Stamps the time and current pin level,
//   - Routes the captured edge to line observation to check for events
//   - and the character decoder.
void ISR_MEM_ACCESS SDI12::routeEdge() {
  // time of this data transition (plus ISR latency)
  const sdi12timer_t thisBitTCNT = READTIME;
  // current RX data level
  const uint8_t pinLevel = digitalRead(_dataPin);
  // pass the time and level to the observeLineEdge function which will determine if any
  // line events occurred
  const uint8_t lineEvents = observeLineEdge(thisBitTCNT, pinLevel);

  // A completed break invalidates any partial character. The same falling edge is
  // still observed above before character decoding decides that LOW cannot start one.
  if ((lineEvents & SDI12_LINE_EVENT_BREAK_COMPLETED) != 0 &&
      _decoder.bitCount != WAITING_FOR_START_BIT) {
    publishEvent(_receiveEventFlags, SDI12_RECEIVE_EVENT_FRAMING_ERROR);
    _lineObserver.breakMinimumReached   = false;
    _lineObserver.markingMinimumReached = false;
    _decoder.bitCount                   = WAITING_FOR_START_BIT;
  }

  // Check how many bit times have passed since the last change
  uint16_t rxBits =
    SDI12Timer::bitTimes(SDI12Timer::timerDelta(thisBitTCNT, _decoder.previousEdge));

#if !(TICKS_PER_SECOND == 31250 && TIMER_INT_SIZE == 8)
  // if we haven't had a bit spacing between the last interrupt, just ignore and move on
  // NOTE: In case of timer/prescaler settings that will rollover with each character,
  // we can't rely on this check!!
  if (rxBits == 0) { return; }
#endif

  // Check if we're ready for a start bit, and if this could possibly be it.
  if (_decoder.bitCount == WAITING_FOR_START_BIT) {
    // If we are waiting for a start bit and the pin is low it's not a start bit, exit
    // Inverse logic start bit = HIGH
    if (pinLevel == LOW) { return; }
    // If the pin is HIGH, this should be a start bit.
    // Thus call startChar(), which sets the decoder bit count to 0 and creates an empty
    // character and a new mask with a 1 in the lowest place.
    publishEvent(_receiveEventFlags, SDI12_RECEIVE_EVENT_START_BIT_OBSERVED);
    startChar();
  } else {
    // If we're not waiting for a start bit, it's because we're in the middle of an
    // incomplete character and therefore this change in the pin state must be from a
    // data, parity, or stop bit.

#if TIMER_INT_SIZE > 8
    if (rxBits > 12) {
      // reset the rx state if more than 12 bits have passed and note a framing error
      publishEvent(_receiveEventFlags, SDI12_RECEIVE_EVENT_FRAMING_ERROR);
      _lineObserver.breakMinimumReached   = false;
      _lineObserver.markingMinimumReached = false;
      _decoder.bitCount                   = WAITING_FOR_START_BIT;
      return;
    }
#endif

    // Calculate how many *data+parity* bits should be left in the current character
    //      - Each character has a total of 10 bits, 1 start bit, 7 data bits, 1 parity
    // bit, and 1 stop bit
    //      - The decoder bit count records how many data + parity bits we've gotten (up
    // to 8)
    //      - We have to treat the parity bit as a data bit because we don't know its
    // state
    //      - Since we're mid character, we know the start bit is past which knocks us
    // down to 9
    //      - There will always be one left over for the stop bit, which will be LOW/1
    uint8_t bitsLeft = 9 - _decoder.bitCount;
    // If the number of bits passed since the last transition is more than then number
    // of bits left on the character we were working on, a new character must have
    // started.
    // Because we're depending on pin **changes** here, and the stop bit at the end of a
    // character is LOW/line idle, we cannot detect the end of a stop bit.  The last
    // change we can detect from a character is the end of the last 0 bit (inverse logic
    // - 0 = HIGH).  The end of the last 0 bit **might** be the start of the (1=LOW=line
    // idle) stop bit, but it bit could actually be the end of start-bit itself - as in
    // the case of the DEL character.  (DEL = 1 HIGH start - 7 LOW (1) data bits - 1 LOW
    // (1) even parity bit - 1 LOW stop bit, last level change before line idle is the
    // end of the start bit)  Because we cannot detect the end of the stop bit, in
    // sequential characters the next change will be the next start bit and it will
    // arrive with the decoder in the middle of the last character. Since we cannot
    // depend on its bit count telling us if we're waiting for a start bit, we have to
    // figure it out by the time passed.
    bool nextCharStarted = (rxBits > bitsLeft);

    // Check how many data+parity bits have been sent in this frame.  This will be
    // different from the rxBits if a new character has started because of the start
    // and stop bits.
    //      - If the total number of bits in this frame is more than the number of
    // data+parity bits remaining in the character, then the number of data+parity bits
    // is equal to the number of bits remaining for the character and parity.
    //      - If the total number of bits in this frame is less than the number of data
    // bits left for the character and parity, then the number of data+parity bits
    // received in this frame is equal to the total number of bits received in this
    // frame.
    // translation:
    //    if nextCharStarted then bitsThisFrame = bitsLeft
    //                       else bitsThisFrame = rxBits
    uint8_t bitsThisFrame = nextCharStarted ? bitsLeft : rxBits;
    // Count the data+parity bits received in the frame.
    _decoder.bitCount += bitsThisFrame;

    // Set all the bits received between the last change and this change
    if (pinLevel == HIGH) {
      // If the current state is HIGH (and it just became so), then all bits between
      // the last change and now must have been LOW.
      // back fill previous bits with 1's (inverse logic - LOW = 1)
      while (bitsThisFrame-- > 0) {
        // for each of the bits that happened in this frame

        _decoder.value |=
          _decoder.mask;  // Add a 1 to the active place of our character value
        _decoder.mask = _decoder.mask << 1;  // Shift the mask up one position
      }
      // And shift the 1 in the mask up by one more position for the current bit.
      // It's HIGH/0 now, so we don't use `|=` with the mask for this last one.
      _decoder.mask = _decoder.mask << 1;
    } else {
      // If the current state is LOW (and it just became so), then this bit is LOW
      // but all bits between the last change and now must have been HIGH

      // pinLevel==LOW
      // previous bits were 0's so only this bit is a 1 (inverse logic - LOW = 1)
      _decoder.mask = _decoder.mask
        << (bitsThisFrame - 1);  // Shift the mask up by the number of bits past
      _decoder.value |=
        _decoder.mask;  // Add that shifted one to the character being created
    }

    // If this was the 8th or more bit then the character and parity are complete.
    // The stop bit may still be outstanding
    if (_decoder.bitCount > 7) {
      // Mask out all but the least significant byte
      // parity handling will be taken care by respective read function
      _decoder.value &= 0xFF;
      charToBuffer(_decoder.value);  // Put the finished character into the buffer

      // if this is LOW, or we haven't exceeded the number of bits in a
      // character (but have gotten all the data bits) then this should be a
      // stop bit and we can start looking for a new start bit.
      if ((pinLevel == LOW) || !nextCharStarted) {
        _decoder.bitCount =
          WAITING_FOR_START_BIT;  // reset the rx state, stop waiting for stop bit
      } else {
        // If we just switched to HIGH, or we've exceeded the total number of
        // bits in a character, then the character must have ended with 1's/LOW,
        // and this new 0/HIGH is actually the start bit of the next character.
        startChar();
      }
    }
  }
  _decoder.previousEdge = thisBitTCNT;  // finally remember this edge timestamp
}

// Put a new character in the buffer
void SDI12::charToBuffer(uint8_t c) {
  publishEvent(_receiveEventFlags, SDI12_RECEIVE_EVENT_CHARACTER_COMPLETED);

  const uint8_t character       = c & 0x7F;
  uint8_t       completionEvent = SDI12_RECEIVE_EVENT_NONE;
  if (character == static_cast<uint8_t>('!')) {
    completionEvent = SDI12_RECEIVE_EVENT_COMMAND_COMPLETED;
  } else if (_previousCharacter == static_cast<uint8_t>('\r') &&
             character == static_cast<uint8_t>('\n')) {
    completionEvent = SDI12_RECEIVE_EVENT_MESSAGE_COMPLETED;
  }
  if (completionEvent != SDI12_RECEIVE_EVENT_NONE) {
    publishEvent(_receiveEventFlags, completionEvent);
    _lineObserver.breakMinimumReached   = false;
    _lineObserver.markingMinimumReached = false;
    _previousCharacter                  = 0;
  } else {
    _previousCharacter = character;
  }

  // Check for a buffer overflow. If not, proceed.
  if ((_rxBufferTail + 1) % SDI12_BUFFER_SIZE == _rxBufferHead) {
    _bufferOverflow = true;
    publishEvent(_receiveEventFlags, SDI12_RECEIVE_EVENT_BUFFER_OVERFLOW);
    _lineObserver.breakMinimumReached   = false;
    _lineObserver.markingMinimumReached = false;
  } else {
    // Save the character, advance buffer tail.
    _rxBuffer[_rxBufferTail] = c;
    _rxBufferTail            = (_rxBufferTail + 1) % SDI12_BUFFER_SIZE;
  }
}

// Define AVR interrupts, if forcing the use of internal interrupts
#if (defined(__AVR__) || defined(ARDUINO_ARCH_AVR)) && defined(SDI12_INTERNAL_PCINT)

// Check if the various interrupt vectors are defined.  If they are the ISR is
// instructed to call handleInterrupt() when they trigger.

#if defined(PCINT0_vect) && !defined(SDI12_PCINT1_ONLY) && \
  !defined(SDI12_PCINT2_ONLY) && !defined(SDI12_PCINT3_ONLY)
ISR(PCINT0_vect) {
  SDI12::handleInterrupt();
}
#endif  // PCINT0_vect

#if defined(PCINT1_vect) && !defined(SDI12_PCINT0_ONLY) && \
  !defined(SDI12_PCINT2_ONLY) && !defined(SDI12_PCINT3_ONLY)
ISR(PCINT1_vect) {
  SDI12::handleInterrupt();
}
#endif  // PCINT1_vect

#if defined(PCINT2_vect) && !defined(SDI12_PCINT0_ONLY) && \
  !defined(SDI12_PCINT1_ONLY) && !defined(SDI12_PCINT3_ONLY)
ISR(PCINT2_vect) {
  SDI12::handleInterrupt();
}
#endif  // PCINT2_vect

#if defined(PCINT3_vect) && !defined(SDI12_PCINT0_ONLY) && \
  !defined(SDI12_PCINT1_ONLY) && !defined(SDI12_PCINT2_ONLY)
ISR(PCINT3_vect) {
  SDI12::handleInterrupt();
}
#endif  // PCINT3_vect

#endif  // SDI12_INTERNAL_PCINT

// cSpell:ignore LIBCALL_ENABLEINTERRUPT PCICR
