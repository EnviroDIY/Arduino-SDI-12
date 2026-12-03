/**
 * @file SDI12Recorder.h
 * @copyright Stroud Water Research Center
 * @license This library is published under the BSD-3 license.
 *
 * @brief High-level SDI-12 recorder (master) implementation following Appendix B of
 * the SDI-12 specification v1.4.
 *
 * This class implements the recorder (data logger) side of the SDI-12 protocol as a
 * transaction executor with guard-condition-based phase advancement, rather than as a
 * finite state machine. It manages command transmission, response collection, retry
 * logic, and validation according to the specification's timing and sequencing rules.
 */

#ifndef SRC_SDI12RECORDER_H_
#define SRC_SDI12RECORDER_H_

#include <Arduino.h>
#include <inttypes.h>
#include "SDI12Config.h"
#include "SDI12.h"
#include "SDI12Protocol.h"

/**
 * @brief High-level SDI-12 recorder transaction executor.
 *
 * A transaction is a complete request-response exchange with a single sensor,
 * including wake-up, command transmission, response collection, validation, and
 * automatic retries according to the SDI-12 specification.
 *
 * Usage:
 * @code{.cpp}
 * SDI12Recorder recorder(mySDI12);
 *
 * void setup() {
 *   mySDI12.begin(dataPin);
 *   SDI12Recorder::Identification info;
 *   if (recorder.identify('0', info)) {
 *     Serial.println(info.vendorID);
 *   } else {
 *     recorder.printRecorderResult(Serial);
 *     Serial.println();
 *   }
 * }
 *
 * void loop() {}
 * @endcode
 */
class SDI12Recorder {
 public:
  /**
   * @brief Terminal result of a transaction.
   *
   * Each result code corresponds to a specific terminal condition. The recorder
   * publishes these results to allow the application to decide on retry strategy
   * (e.g., try a different sensor, abandon this measurement, etc.).
   */
  typedef enum RecorderResult : uint8_t {
    /// Transaction is in progress or has not been started
    RESULT_NONE = 0x00,
    /// Transaction completed successfully; response is valid and available
    RESULT_SUCCESS = 0x01,
    /// No response was received within the maximum allowed time
    RESULT_NO_RESPONSE = 0x02,
    /// Response arrived but had invalid framing or parity
    RESULT_FRAMING_ERROR = 0x03,
    /// Response address does not match the command address
    RESULT_WRONG_ADDRESS = 0x04,
    /// CRC validation failed (if CRC was requested)
    RESULT_CRC_ERROR = 0x05,
    /// Response buffer overflowed before response completed
    RESULT_BUFFER_OVERFLOW = 0x06,
    /// Response-specific format validation failed
    RESULT_MALFORMED_RESPONSE = 0x07,
    /// Response deadline (command-specific max time) was exceeded
    RESULT_RESPONSE_TIMEOUT = 0x08,
    /// Overall transaction deadline was exceeded (retries not attempted)
    RESULT_TRANSACTION_TIMEOUT = 0x09,
    /// Transaction was cancelled by the application
    RESULT_CANCELLED = 0x0A,
    /// The supplied sensor address is not valid for the requested operation
    RESULT_INVALID_ADDRESS = 0x0B,
    /// A command-specific argument is outside its permitted range
    RESULT_INVALID_COMMAND_ARGUMENT = 0x0C,
    /// A new operation was rejected because another operation is active
    RESULT_BUSY = 0x0D,
    /// No tracking slot is available for a new pending sensor transaction
    RESULT_CONTEXT_CAPACITY = 0x0E,
    /// The requested operation requires pending measurement context
    RESULT_CONTEXT_REQUIRED = 0x0F,
    /// The caller-provided data buffer cannot hold all returned values
    RESULT_DATA_BUFFER_TOO_SMALL = 0x10,
    /// The sensor reported that its pending measurement was aborted
    RESULT_MEASUREMENT_ABORTED = 0x11,
    /// The advertised value count was not received by the end of D9
    RESULT_INCOMPLETE_DATA = 0x12,
    /// All protocol-required retry attempts were exhausted
    RESULT_RETRIES_EXHAUSTED = 0x13,
    /// Another recorder break interrupted a normal measurement workflow
    RESULT_UNEXPECTED_BREAK = 0x14
  } RecorderResult;

  /** @brief Parsed response to an SDI-12 identification command. */
  struct Identification {
    /** Sensor address that returned the identification response. */
    char address;
    /** Two-character SDI-12 compatibility version, followed by a null terminator. */
    char sdi12Version[3];
    /** Eight-character vendor identification, followed by a null terminator. */
    char vendorID[9];
    /** Six-character sensor model, followed by a null terminator. */
    char sensorModel[7];
    /** Three-character sensor version, followed by a null terminator. */
    char sensorVersion[4];
    /** Optional sensor information of up to 13 characters, null-terminated. */
    char sensorInfo[14];
  };

  /** @brief Retained measurement state for one sensor address. */
  typedef enum MeasurementState : uint8_t {
    /// No pending measurement context is retained for the address
    MEASUREMENT_NONE = 0x00,
    /// A concurrent measurement is still within its advertised measurement time
    MEASUREMENT_RUNNING = 0x01,
    /// Measurement data are ready to retrieve
    MEASUREMENT_READY = 0x02
  } MeasurementState;

 private:
  /**
   * @brief Internal phase of the transaction executor.
   *
   * These phases follow the recorder flowchart in SDI-12 Appendix B, but are
   * organized as a procedural sequence with guard conditions rather than as a
   * traditional finite state machine.
   */
  typedef enum Phase : uint8_t {
    /// No transaction is active
    PHASE_IDLE = 0x00,
    /// Transmitting the wake-up break (spacing)
    PHASE_BREAK = 0x01,
    /// Waiting for pre-command marking minimum
    PHASE_PRECOMMAND_MARK = 0x02,
    /// Transmitting the command
    PHASE_TRANSMITTING = 0x03,
    /// Waiting for response start bit
    PHASE_WAITING_RESPONSE = 0x04,
    /// Receiving response characters
    PHASE_RECEIVING = 0x05,
    /// Validating response format and content
    PHASE_VALIDATING = 0x06,
    /// Determining whether to retry or terminate
    PHASE_DECIDING_RETRY = 0x07,
    /// Waiting for a normal measurement service request or its advertised ready time
    PHASE_WAITING_SERVICE_REQUEST = 0x08,
    /// Receiving a normal measurement service request
    PHASE_RECEIVING_SERVICE_REQUEST = 0x09,
    /// Waiting for a concurrent measurement's advertised ready time
    PHASE_WAITING_DATA_READY = 0x0A,
    /// Discarding the remainder of an invalid response before retrying
    PHASE_DRAINING_RESPONSE = 0x0B,
    /// Waiting after a successful sensor address change
    PHASE_WAITING_ADDRESS_CHANGE = 0x0C
  } Phase;

  /** @brief Typed identity of the active recorder operation. */
  typedef enum Operation : uint8_t {
    OPERATION_NONE = 0x00,
    OPERATION_ADDRESS_QUERY,
    OPERATION_ACKNOWLEDGEMENT,
    OPERATION_IDENTIFICATION,
    OPERATION_CHANGE_ADDRESS,
    OPERATION_MEASUREMENT,
    OPERATION_CONCURRENT_MEASUREMENT,
    OPERATION_DATA,
    OPERATION_CONTINUOUS_DATA,
    OPERATION_RAW_COMMAND
  } Operation;

 public:
  /**
   * @brief Construct a recorder bound to an SDI12 transport instance.
   *
   * @param sdi12 Reference to the SDI12 object that owns the data line.
   */
  explicit SDI12Recorder(SDI12& sdi12);

  /**
   * @brief Query the address of the only sensor attached to the bus, blocking until
   * completion.
   *
   * Sends `?!` and accepts exactly one valid sensor address followed by CR/LF.
   *
   * @return The sensor address, or the null character on failure. Use result() for the
   *         detailed terminal reason.
   */
  char queryAddress();

  /**
   * @brief Request acknowledgement from one sensor, blocking until completion.
   *
   * Sends `a!` and requires the addressed sensor to return exactly `a` followed by
   * CR/LF.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   * @return true only when the correctly addressed acknowledgement is validated.
   */
  bool requestAcknowledgement(char address);

  /**
   * @brief Request and parse identification information, blocking until completion.
   *
   * Sends `aI!` and validates the fixed identification fields plus the optional
   * 0-13 character sensor-information field.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   * @param identification Destination updated only after a validated response.
   * @return true when @p identification was updated; otherwise false.
   */
  bool identify(char address, Identification& identification);

  /**
   * @brief Change a sensor address, blocking until completion.
   *
   * Sends `aAb!` and requires the sensor to acknowledge with the new address followed
   * by CR/LF. After the acknowledgement, this function waits one second for the sensor
   * to finish processing the address change.
   *
   * @param oldAddress Current sensor address.
   * @param newAddress New sensor address.
   * @return true only when the new address is acknowledged.
   */
  bool changeAddress(char oldAddress, char newAddress);

  /**
   * @brief Start a non-blocking address query.
   *
   * Call update() until isOperationComplete() is true, then read queriedAddress()
   * after a successful result.
   */
  void startQueryAddress();

  /**
   * @brief Start a non-blocking acknowledgement request.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   */
  void startRequestAcknowledgement(char address);

  /**
   * @brief Start a non-blocking identification request.
   *
   * Call update() until isOperationComplete() is true, then read identification()
   * after a successful result.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   */
  void startIdentify(char address);

  /**
   * @brief Start a non-blocking address-change request.
   *
   * The operation remains busy for one second after a valid acknowledgement so the
   * sensor can finish processing the address change.
   *
   * @param oldAddress Current sensor address.
   * @param newAddress New sensor address.
   */
  void startChangeAddress(char oldAddress, char newAddress);

  /**
   * @brief Start a non-blocking normal measurement request.
   *
   * Sends `aM!`, `aM1!` through `aM9!`, `aMC!`, or `aMC1!` through `aMC9!`.
   * After validating the acknowledgement, the recorder remains busy until the sensor
   * sends its service request or the advertised measurement time expires. On success,
   * the pending data context is retained for a later data request.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   * @param measurementNumber Zero for the unnumbered command, or 1 through 9.
   * @param requestCRC true to request the `MC` command family and require CRC on the
   *                   later data response.
   */
  void startMeasurement(char address, uint8_t measurementNumber = 0U,
                        bool requestCRC = false);

  /**
   * @brief Start a non-blocking concurrent measurement request.
   *
   * Sends `aC!`, `aC1!` through `aC9!`, `aCC!`, or `aCC1!` through `aCC9!`.
   * The executor operation completes after a valid `atttnn` acknowledgement while
   * the per-address measurement context remains running or ready independently.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   * @param measurementNumber Zero for the unnumbered command, or 1 through 9.
   * @param requestCRC true to request the `CC` command family and require CRC on the
   *                   later data response.
   */
  void startConcurrentMeasurement(char address, uint8_t measurementNumber = 0U,
                                  bool requestCRC = false);

  /**
   * @brief Request one continuous measurement and retrieve its values, blocking
   * until completion.
   *
   * Sends `aR0!` through `aR9!` or `aRC0!` through `aRC9!`. Each data option is an
   * independent measurement; options do not need to be requested in sequence. An
   * address-only response is a successful zero-value result indicating that the sensor
   * cannot provide the requested continuous measurement.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   * @param values Caller-owned destination for parsed values. May be null only when
   *               @p capacity is zero.
   * @param capacity Number of float elements available in @p values.
   * @param dataOption Continuous measurement data option from 0 through 9.
   * @param requestCRC true to use the `RC` command family and validate the response
   * CRC.
   * @return Number of values written on success, or zero on failure or a valid
   *         zero-value response. Use result() to distinguish those outcomes.
   */
  size_t requestContinuousData(char address, float* values, size_t capacity,
                               uint8_t dataOption, bool requestCRC);

  /**
   * @brief Start a non-blocking continuous measurement data request.
   *
   * Sends `aR0!` through `aR9!` or `aRC0!` through `aRC9!` and strictly validates the
   * immediate data response. Call update() until isOperationComplete() is true. The
   * caller-owned buffer must remain valid and must not be modified until the operation
   * completes or is cancelled.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   * @param values Caller-owned destination for parsed values. May be null only when
   *               @p capacity is zero.
   * @param capacity Number of float elements available in @p values.
   * @param dataOption Continuous measurement data option from 0 through 9.
   * @param requestCRC true to use the `RC` command family and validate the response
   * CRC.
   */
  void startRequestContinuousData(char address, float* values, size_t capacity,
                                  uint8_t dataOption, bool requestCRC);

  /**
   * @brief Retrieve all values from a retained measurement context.
   *
   * The recorder waits for a concurrent measurement to become ready, then generates
   * `D0` through `D9` as needed. Each response is strictly validated and an optional
   * CRC is checked according to the measurement that established the context.
   *
   * Call update() until isOperationComplete() is true. The caller-owned buffer must
   * remain valid and must not be modified until the operation completes or is
   * cancelled. Values from each accepted data block are appended exactly once.
   *
   * @param address Sensor address with retained measurement context.
   * @param values Caller-owned destination for the parsed values. May be null only
   *               when the advertised value count is zero.
   * @param capacity Number of float elements available in @p values.
   *
   * @note If @p capacity is smaller than the advertised count, the operation is
   *       rejected without transmitting and the context remains available.
   */
  void requestData(char address, float* values, size_t capacity);

  /**
   * @brief Attempt to retrieve all retained measurement values immediately.
   *
   * This diagnostic variant starts with `D0` immediately, even when a retained
   * concurrent measurement has not reached its advertised ready time. It uses the
   * same typed response parsing, CRC validation, and `D0` through `D9` workflow as
   * requestData(), but transmits each data command only once. Disabling retries keeps
   * a later successful response from being attributed to the original probe time.
   *
   * Call update() until isOperationComplete() is true. The caller-owned buffer must
   * remain valid and must not be modified until the operation completes or is
   * cancelled.
   *
   * @param address Sensor address with retained measurement context.
   * @param values Caller-owned destination for the parsed values. May be null only
   *               when the advertised value count is zero.
   * @param capacity Number of float elements available in @p values.
   *
   * @warning An early data command may abort a concurrent measurement that is not yet
   *          ready. Use requestData() for normal recorder operation.
   */
  void requestDataImmediately(char address, float* values, size_t capacity);

  /**
   * @brief Perform a normal measurement and retrieve all of its values, blocking
   * until completion.
   *
   * This convenience method drives startMeasurement(), update(), and requestData()
   * without duplicating their command, validation, retry, or context logic.
   *
   * @param address Sensor address from `0`-`9`, `a`-`z`, or `A`-`Z`.
   * @param values Caller-owned destination for parsed values.
   * @param capacity Number of float elements available in @p values.
   * @param measurementNumber Zero for the unnumbered command, or 1 through 9.
   * @param requestCRC true to use the `MC` command family and validate response CRCs.
   * @return Number of values written on success, or zero on failure. Use result() to
   *         distinguish failure from a successful zero-value result.
   */
  size_t measure(char address, float* values, size_t capacity,
                 uint8_t measurementNumber = 0U, bool requestCRC = false);

  /**
   * @brief Retrieve the retained measurement state for one sensor address.
   *
   * Concurrent readiness is evaluated with rollover-safe elapsed-time arithmetic.
   * This query does not start a bus operation or change executor completion state.
   *
   * @param address Sensor address to query.
   * @return No context, concurrent measurement running, or data ready.
   */
  MeasurementState measurementState(char address) const;

  /**
   * @brief Check whether retained measurement data are ready for one sensor.
   *
   * @param address Sensor address to query.
   * @return true when measurementState() is MEASUREMENT_READY.
   */
  bool isMeasurementReady(char address) const {
    return measurementState(address) == MEASUREMENT_READY;
  }

  /**
   * @brief Start a low-level raw command transaction.
   *
   * This secondary interface supports manufacturer-specific extended commands and
   * commands that do not yet have a typed recorder operation. The recorder transmits
   * @p address, the unchanged @p command body, and a terminating exclamation point.
   * It applies the normal break and retry policy, but only requires a non-empty
   * response whose first character matches @p address. The remainder of the response
   * is retained without command-specific validation or CRC checking.
   *
   * Call update() until isOperationComplete() is true, then inspect result() and
   * response(). Prefer a typed recorder method whenever one represents the desired
   * standard command because typed methods provide command-specific validation and
   * automatic multi-command workflows.
   *
   * @param address The SDI-12 address (0-9, a-z, A-Z) of the sensor to query.
   * @param command The command body to transmit, without the address or terminating
   *                exclamation point. For example, "X" becomes "[address]X!" on the
   *                wire.
   *
   * @note If a transaction is already in progress, the request is rejected with
   *       RESULT_BUSY and the active transaction continues unchanged.
   * @note Transmission invalidates retained measurement context for @p address. A raw
   *       transaction never establishes replacement measurement or CRC context.
   * @note The caller is responsible for interpreting the opaque response and for any
   *       command-specific validation not described above.
   */
  void startRawCommand(char address, const String& command);

  /**
   * @brief Advance the transaction state machine.
   *
   * Call this method repeatedly (typically in loop()) to drive the transaction
   * forward through its phases: break, mark, transmit, wait, receive, validate,
   * and retry-decision phases. The method performs all work for the current phase
   * and may move to the next phase if guard conditions are satisfied.
   *
   * The method returns immediately if no work is needed in the current phase
   * (e.g., waiting for a deadline). It is safe to call update() frequently
   * without penalty.
   *
   * @note This is a non-blocking, asynchronous method. It does not wait for
   *       response or retry timers; instead, it checks elapsed time and returns.
   */
  void update();

  /**
   * @brief Check if a transaction is currently active.
   *
   * @return true if an operation has been started and has not yet completed or been
   *         cancelled.
   */
  bool isBusy() const {
    return _phase != PHASE_IDLE;
  }

  /**
   * @brief Check if the current executor operation has completed.
   *
   * @return true if the active operation has reached a terminal state (success or
   *         failure) and result() may be queried.
   *
   * @note This reports executor completion only. Concurrent-measurement readiness is
   *       retained and queried separately for each sensor address.
   */
  bool isOperationComplete() const {
    return _result != RESULT_NONE && !isBusy();
  }

  /**
   * @brief Retrieve the terminal result of the completed transaction.
   *
   * @return The result code. Returns RESULT_BUSY immediately after an operation was
   *         rejected while another transaction is active. Otherwise returns
   *         RESULT_NONE while the transaction is in progress.
   *
   * @see RecorderResult
   */
  RecorderResult result() const {
    return _startResult == RESULT_NONE ? _result : _startResult;
  }

  /**
   * @brief Print a human-readable description of the current recorder result.
   *
   * The text describes the same RecorderResult returned by result(). No trailing
   * newline is printed.
   *
   * @param printStream Stream that will receive the description.
   */
  void printRecorderResult(Stream& printStream) const;

  /**
   * @brief Retrieve the current executor phase.
   * @return The current phase of the executor.
   */
  Phase getPhase() const {
    return _phase;
  }

  /**
   * @brief Print a human-readable description of the current executor phase.
   *
   * No trailing newline is printed.
   *
   * @param printStream Stream that will receive the description.
   */
  void printPhase(Stream& printStream) const;

  /**
   * @brief Retrieve the last command sent to the sensor.
   *
   * @return The last command as a String object.
   */
  String getLastCommand() const;

  /**
   * @brief Print the last command sent to the sensor.
   *
   * Prints the last command (stored in _typedCommand) to the specified stream.  No
   * header or trailing newline is printed.
   *
   * @param printStream Stream that will receive the text.
   */
  void printLastCommand(Stream& printStream);

  /**
   * @brief Retrieve the in-process operation.
   *
   * @return The in-process operation.
   */
  Operation getOperation() const {
    return _operation;
  }

  /**
   * @brief Print a human-readable description of the current recorder operation.
   *
   * No trailing newline is printed.
   *
   * @param printStream Stream that will receive the text.
   */
  void printOperation(Stream& printStream);

  /**
   * @brief Print parsed sensor identification fields with descriptive labels.
   *
   * A trailing newline is printed after the sensor-information field.
   *
   * @param identification Parsed identification information to print.
   * @param printStream Stream that will receive the identification information.
   */
  static void printSensorInfo(const Identification& identification,
                              Stream&               printStream);

  /**
   * @brief Retrieve the address returned by a successful address query.
   *
   * @return The queried sensor address, or the null character when no successful
   *         address query is available.
   */
  char queriedAddress() const {
    return _queriedAddress;
  }

  /**
   * @brief Retrieve the address returned by a successful acknowledgement.
   *
   * This accessor applies to requestAcknowledgement() and changeAddress().
   *
   * @return The acknowledged address, or the null character when unavailable.
   */
  char acknowledgedAddress() const {
    return _acknowledgedAddress;
  }

  /**
   * @brief Retrieve the most recently parsed identification fields.
   *
   * @return Recorder-owned identification storage. Its fields are empty unless the
   *         most recent identification operation completed successfully.
   */
  const Identification& identification() const {
    return _identification;
  }

  /**
   * @brief Retrieve the advertised time for the most recent measurement request.
   *
   * @return Measurement time in seconds from a validated `atttn` or `atttnn`
   *         response, or zero when unavailable or when the sensor reported immediate
   *         readiness.
   */
  uint16_t measurementSeconds() const {
    return _measurementSeconds;
  }

  /**
   * @brief Check whether the most recent normal measurement completed by service
   * request.
   *
   * @return true when a validated service request ended the measurement wait; false
   *         when the advertised time elapsed or no valid service request is available.
   */
  bool measurementServiceRequestReceived() const {
    return _measurementServiceRequestReceived;
  }

  /**
   * @brief Retrieve when the most recent normal-measurement service request began.
   *
   * @return Milliseconds from completion of the validated measurement acknowledgement
   *         to observation of the service-request start bit. The value is valid only
   *         when measurementServiceRequestReceived() returns true.
   */
  uint32_t measurementServiceRequestMillis() const {
    return _measurementServiceRequestMillis;
  }

  /**
   * @brief Retrieve when the most recent measurement acknowledgement was validated.
   *
   * @return The millis() timestamp captured after validating the acknowledgement for
   *         a normal or concurrent measurement. The value is valid after a successful
   *         measurement-start operation and until another operation is started.
   */
  uint32_t measurementAcknowledgementMillis() const {
    return _measurementWaitStart;
  }

  /**
   * @brief Retrieve the advertised value count for the most recent measurement.
   *
   * @return Expected number of values from a validated `atttn` response, or zero when
   *         unavailable.
   */
  uint8_t expectedValueCount() const {
    return _expectedValueCount;
  }

  /**
   * @brief Retrieve the number of values accepted by the current data workflow.
   *
   * @return Number of values written to the caller-owned data buffer.
   */
  size_t dataValueCount() const {
    return _dataValueCount;
  }

  /**
   * @brief Retrieve the collected response, if successful.
   *
   * @return The null-terminated response payload. Protocol envelope characters that
   *         have already been validated, including the address, CRC, and CR+LF
   *         terminator, are excluded.
   *
   * @note This is only valid if result() == RESULT_SUCCESS.
   * @note The returned pointer remains valid until the response is cleared, another
   *       command is started, or this recorder is destroyed.
   */
  const char* response() const {
    return _response;
  }

  /**
   * @brief Retrieve the number of payload characters in response().
   *
   * @return The response payload length, excluding the null terminator.
   */
  size_t responseLength() const {
    return _responseLength;
  }

  /**
   * @brief Copy the response payload into an application-owned buffer.
   *
   * Copies at most @p capacity minus one characters and null-terminates the
   * destination whenever @p destination is not null and @p capacity is greater than
   * zero. Compare the return value with @p capacity to detect truncation.
   *
   * @param destination Buffer that will receive the response payload. May be null only
   *                    when @p capacity is zero.
   * @param capacity Total destination capacity, including its null terminator.
   * @return The complete response payload length, excluding the null terminator.
   *
   * @note The response is only valid if result() == RESULT_SUCCESS.
   */
  size_t copyResponse(char* destination, size_t capacity) const;

  /**
   * @brief Cancel the current transaction and return to idle.
   *
   * Stops all retry logic, releases the SDI-12 transport to listening, and resets the
   * transaction executor to PHASE_IDLE. The result will be set to RESULT_CANCELLED.
   */
  void cancel();

  /**
   * @brief Clear the collected response payload.
   *
   * This does not change the current transaction phase or SDI-12 line state.
   */
  void clearResponse() {
    _responseLength = 0;
    _response[0]    = '\0';
  }

 private:
  /** @brief Measurement phase retained for one sensor address. */
  typedef enum ContextPhase : uint8_t {
    CONTEXT_PHASE_NONE               = 0x00,
    CONTEXT_PHASE_CONCURRENT_RUNNING = 0x01,
    CONTEXT_PHASE_DATA_READY         = 0x02
  } ContextPhase;

  /** @brief Fixed per-address state retained between typed recorder operations. */
  struct MeasurementContext {
    uint32_t     readyAt;
    char         address;
    ContextPhase phase;
    uint8_t      expectedValueCount;
    bool         crcExpected;
  };

  // References and configuration
  SDI12&    _sdi12;       ///< The SDI12 transport instance
  Operation _operation;   ///< Identity supplied directly by the starting API
  char      _address;     ///< Target sensor address
  String    _rawCommand;  ///< Raw command body (without address or '!')

  enum : uint8_t {
    /** Storage for the longest command in the typed Phase 6 scope, including null. */
    kTypedCommandBufferSize = 6U
  };

  char    _typedCommand[kTypedCommandBufferSize];  ///< Complete typed wire command
  uint8_t _typedCommandLength;                     ///< Typed command bytes before null

  uint32_t _txnStartTime;           ///< millis() at transaction start
  uint32_t _txnTimeoutMs;           ///< Overall transaction deadline
  uint32_t _responseTimeoutMicros;  ///< Current response-completion deadline

  // Current phase and phase timings
  Phase    _phase;
  bool     _phaseStarted;       ///< Whether the current phase action has started
  uint32_t _phaseStartTime;     ///< micros() at phase start
  uint32_t _commandStopTime;    ///< micros() when last command stop bit ended
  uint32_t _responseStartTime;  ///< micros() when the current response was observed

  // Attempt tracking (retry logic)
  uint8_t _sequenceCount;            ///< Current retry sequence number (1-3)
  bool    _breakTransmitted;         ///< Whether this top-level command sent a break
  uint8_t _attemptCount;             ///< No-break retries in current sequence (0-2)
  bool    _automaticRetriesEnabled;  ///< Whether the active operation may retry

  // Validated service request used only for first-attempt break selection
  char _serviceRequestAddress;   ///< Address returned by the retained service request
  uint32_t _serviceRequestTime;  ///< micros() when its response ended

  // Per-address measurement context
  MeasurementContext _contexts[SDI12_RECORDER_CONTEXT_SLOTS];
  uint8_t            _reservedContextSlot;  ///< Slot reserved by the active operation

  // Active measurement workflow
  bool     _measurementRequestsCRC;         ///< CRC policy to commit after readiness
  uint16_t _measurementSeconds;             ///< Parsed `ttt` acknowledgement field
  uint8_t  _expectedValueCount;             ///< Parsed `n` acknowledgement field
  uint32_t _measurementWaitStart;           ///< millis() at acknowledgement completion
  bool _measurementServiceRequestReceived;  ///< Whether a valid request ended the wait
  uint32_t _measurementServiceRequestMillis;  ///< Request start after acknowledgement

  // Active ASCII data workflow
  float*  _dataValues;         ///< Caller-owned destination retained during operation
  uint8_t _dataCapacity;       ///< Relevant float elements in the caller buffer
  uint8_t _dataContextSlot;    ///< Retained context used by the data workflow
  uint8_t _dataCommandNumber;  ///< Current `D` command or `R` data option
  uint8_t _dataValueCount;     ///< Values accepted from completed data blocks
  bool    _dataCRCExpected;    ///< CRC policy copied from retained context

  // Response collection
  char           _response[SDI12_RECORDER_RESPONSE_BUFFER_SIZE];
  uint8_t        _responseLength;
  uint8_t        _pendingReceiveEvents;
  RecorderResult _result;
  RecorderResult _retryFailureResult;  ///< First non-NO_RESPONSE retry failure
  RecorderResult _startResult;  ///< Immediate rejection of the latest start request

  // Recorder-owned parsed outputs
  char           _queriedAddress;
  char           _acknowledgedAddress;
  Identification _identification;

  // Private helper methods

  /** @brief Reject a new operation when the recorder is already busy.
   * @return true when the operation was rejected; otherwise false. */
  bool _rejectIfBusy();
  /** @brief Publish an immediate operation rejection.
   * @param reason Result explaining why the operation was rejected. */
  void _rejectOperation(RecorderResult reason);
  /** @brief Initialize execution state for an accepted operation. */
  void _beginOperation();
  /** @brief Initialize a typed command operation.
   * @param operation Operation represented by the command.
   * @param address Target sensor address.
   * @param commandLength Number of command bytes before the null terminator. */
  void _beginTypedOperation(Operation operation, char address, uint8_t commandLength);
  /** @brief Run updates until the active blocking operation completes. */
  void _waitForCompletion();
  /** @brief Clear receive state before an attempt or service-request retry. */
  void _resetAttemptReception();
  /** @brief Clear parsed outputs associated with the previous operation. */
  void _clearOperationOutputs();
  /** @brief Find retained measurement context for a sensor.
   * @param address Sensor address to find.
   * @return Matching slot, or `SDI12_RECORDER_CONTEXT_SLOTS` when none exists. */
  uint8_t _findContext(char address) const;
  /** @brief Find an existing or available context slot without modifying it.
   * @param address Sensor address that will own the slot.
   * @return Suitable slot, or `SDI12_RECORDER_CONTEXT_SLOTS` when none is available. */
  uint8_t _reserveContext(char address) const;
  /** @brief Release one retained measurement context.
   * @param slot Context slot to release. */
  void _releaseContext(uint8_t slot);
  /** @brief Invalidate retained context for one sensor.
   * @param address Sensor address whose context is invalidated. */
  void _invalidateContext(char address);
  /** @brief Invalidate only a still-running context for one sensor.
   * @param address Sensor address whose running context is invalidated. */
  void _invalidateRunningContext(char address);
  /** @brief Invalidate every retained measurement context. */
  void _invalidateAllContexts();
  /** @brief Apply operation-specific context invalidation before the first attempt of
   * the first retry sequence. */
  void _applyContextInvalidationForTransmission();
  /** @brief Commit the reserved normal-measurement context as ready. */
  void _commitReadyMeasurementContext();
  /** @brief Commit acknowledgement details for a concurrent measurement. */
  void _commitConcurrentMeasurementContext();
  /** @brief Start a typed data request using retained measurement context.
   * @param address Target sensor address.
   * @param values Caller-owned destination, which must be non-null when capacity is
   * nonzero.
   * @param capacity Number of float elements available in @p values.
   * @param waitUntilReady Whether to wait for the retained ready time before
   * transmitting.
   * @param automaticRetries Whether the request may use automatic retries. */
  void _startDataRequest(char address, float* values, size_t capacity,
                         bool waitUntilReady, bool automaticRetries);
  /** @brief Prepare and start the next `D` command in a data sequence. */
  void _startNextDataCommand();
  /** @brief Test a rollover-safe millisecond deadline.
   * @param readyAt Deadline to test.
   * @return true when the deadline has been reached; otherwise false. */
  static bool _readyAtReached(uint32_t readyAt);
  /** @brief Copy available transport characters into recorder response storage.
   * @return true when all available characters were accepted; otherwise false. */
  bool _collectResponseCharacters();
  /** @brief Validate the active operation's complete response.
   * @return Typed validation result. */
  RecorderResult _validateResponse();
  /** @brief Validate and stage values from a complete data response.
   * @return Typed validation result. */
  RecorderResult _validateDataResponse();
  /** @brief Validate the address at the start of the response.
   * @param expectedAddress Address required by the active operation.
   * @return Address validation result. */
  RecorderResult _validateExpectedAddress(char expectedAddress) const;
  /** @brief Test whether the collected response ends in `CRLF`.
   * @return true when the response has the required terminator. */
  bool _hasResponseTerminator() const;
  /** @brief Test whether one byte is printable 7-bit ASCII.
   * @param value Byte to test.
   * @return true when @p value is printable ASCII. */
  static bool _isPrintableAscii(char value);
  /** @brief Parse signed ASCII values from a validated response range.
   * @param begin First response index to parse.
   * @param end One-past-last response index to parse.
   * @param destination Optional output array; null is valid for validation-only
   * parsing.
   * @param valueCount Receives the number of parsed values.
   * @return true when the complete range contains valid values; otherwise false. */
  bool _parseDataValues(uint8_t begin, uint8_t end, float* destination,
                        uint8_t& valueCount) const;
  /** @brief Remove the validated address and `CRLF` envelope from the response. */
  void _stripResponseEnvelope();
  /** @brief Decide whether the next first attempt requires a break.
   * @return true when a break must precede transmission. */
  bool _shouldTransmitBreak() const;
  /** @brief Change phases and reset the per-phase start latch.
   * @param nextPhase Phase to enter. */
  void _transitionTo(Phase nextPhase);
  /** @brief Publish the current operation result.
   * @param reason Result to publish. */
  void _setResult(RecorderResult reason);

  // Phase implementations

  /// @brief Sends a break signal to the sensor.
  /// This blocks while the break signal is being transmitted, but does not disable any
  /// interrupts
  void _phase_break();
  /// @brief Send a pre-command mark to the sensor.
  /// This blocks while the pre-command mark is being transmitted, but does not disable
  /// any interrupts
  void _phase_precommand_mark();
  /// @brief Handle the transmitting phase of the transaction.
  /// This blocks while the command is being transmitted.  All interrupts are disabled
  /// while each character is transmitted for processors under 48MHz.
  void _phase_transmitting();
  /// @brief Handle the waiting for response phase of the transaction.
  void _phase_waiting_response();
  /// @brief Handle the receiving phase of the transaction.
  void _phase_receiving();
  /// @brief Discard the remainder of an invalid response before retrying.
  void _phase_draining_response();
  /// @brief Handle the validating phase of the transaction.
  void _phase_validating();
  /// @brief Handle the deciding retry phase of the transaction.
  void _phase_deciding_retry();
  /// @brief Wait for a normal measurement service request or advertised ready time.
  void _phase_waiting_service_request();
  /// @brief Receive and validate a normal measurement service request.
  void _phase_receiving_service_request();
  /// @brief Wait until retained concurrent data may be requested.
  void _phase_waiting_data_ready();
  /// @brief Wait for a sensor to finish processing a successful address change.
  void _phase_waiting_address_change();
};

#endif  // SRC_SDI12RECORDER_H_

// cSpell:ignore atttnn atttn
