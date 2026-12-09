// Water-hammer solver core (C++17), dimension-less 1-D linear MOC model.
//
// This is the bench-linkable solver delivered with the service.  The same
// core backs the HTTP server and the `water-hammer-cli` tool; the C ABI at
// the bottom lets a C/Python/other test bench link `libwaterhammer` and drive
// the exact request/response JSON without HTTP.
//
// Numerical model (identical to the original Python /water-hammer reference):
//   dh/dt + dv/dx = 0 ;  dv/dt + dh/dx = 0
//   initial h = 0, v = 1 ; upstream reservoir h(0,t) = 0 (sign-flipping)
//   valve balance v(1,t) = qv(t) + C * dh(1,t)/dt   (C = 0: accumulator off)
// Internal integration step 1/8192; output grid 1/128 (64 internal steps).
//
// Checkpointing
// -------------
// The only wave history the recurrence ever recalls is the one-way round-trip
// delay of 2 s = 16384 internal steps.  The engine therefore keeps a single
// double per delayed step (the outgoing valve invariant g = 2h - jp) in a
// ring of 16384 entries (~128 KiB).  A serialized state is a self-contained
// base64 token (<= ~175 KiB, well under the 256 KiB limit) that can be carried
// across processes and used to continue any number of segments; waves emitted
// before a breakpoint are still recalled at their original absolute times.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "json.hpp"

namespace wh {

// ---- numerical constants (must match the reference contract) ----
constexpr double INTERNAL_DT = 1.0 / 8192.0;
constexpr double OUTPUT_DT = 1.0 / 128.0;
constexpr int INTERNAL_PER_OUTPUT = 64;          // OUTPUT_DT / INTERNAL_DT
constexpr int ROUND_TRIP_STEPS = 16384;          // 2.0 / INTERNAL_DT
constexpr int OUTPUT_SAMPLES_FULL = 513;         // t = 0 .. 4 inclusive
constexpr double FULL_WINDOW_END = 4.0;
constexpr int MAX_CUMULATIVE_UNITS = 128 * 16;   // 1/128 units, cumulative <= 16
constexpr uint64_t MAX_CUMULATIVE_STEPS =
    (uint64_t)MAX_CUMULATIVE_UNITS * INTERNAL_PER_OUTPUT;  // 131072
constexpr size_t STATE_LIMIT_BYTES = 256u * 1024u;        // 256 KiB

constexpr double CLOSURE_MIN = 0.25;
constexpr double CLOSURE_MAX = 1.0;
constexpr double COMPLIANCE_MIN = 1e-6;
constexpr double COMPLIANCE_MAX = 1.0;

// Raised for any invalid request / corrupt checkpoint; the HTTP layer maps
// these to 4xx responses.
struct WhError : std::exception {
    int http_status;
    std::string message;
    explicit WhError(const std::string& msg, int status = 400)
        : http_status(status), message(msg) {}
    const char* what() const noexcept override { return message.c_str(); }
};

// One segment specification.  `units` is the duration in integer multiples of
// 1/128 (>= 1).  When `hold` is true the valve flow stays at the segment
// start value; otherwise it is linearly ramped from the start value to
// `target_flow` (which must be finite and >= 0).
struct SegmentSpec {
    int units = 0;
    bool hold = false;
    bool has_target = false;
    double target_flow = 0.0;
};

struct Series {
    std::vector<double> times;          // cumulative global times, step 1/128
    std::vector<double> pressure;       // h(1, t): valve-front relative pressure
    std::vector<double> volume_change;  // V(t) = C * h (0 when C == 0)
    std::vector<double> valve_flow;     // qv(t) at the same samples
};

struct SegmentResult {
    int segment_index = 0;             // 1-based count including this segment
    double compliance = 0.0;
    bool accumulator_installed = false;
    double start_time = 0.0;
    double end_time = 0.0;
    double duration = 0.0;
    double flow_start = 1.0;
    double flow_end = 1.0;
    bool flow_held = false;
    Series series;
    std::string state_b64;             // opaque continuation token
    size_t state_decoded_bytes = 0;    // raw checkpoint size
    size_t state_token_length = 0;     // base64 token length
};

struct FullResult {
    std::vector<double> times;
    std::vector<double> pressure;
    std::vector<double> volume_change;
    double max_pressure_reading = 0.0;  // max |h| on the output grid
    double peak_pressure = 0.0;          // max h
};

// Validation ---------------------------------------------------------------

// Validates the original-range compliance: exactly 0 (accumulator removed)
// or [1e-6, 1].  Throws WhError(400) otherwise.
double validateCompliance(double c);

// Validates a segment duration given in seconds: must be a positive integer
// multiple of 1/128 (within floating-point tolerance).  Returns the unit count.
int durationToUnits(double seconds);

// Same, but the caller already has an integer unit count.
int validateUnits(int units);

// Original GET|POST /water-hammer computation (closure ramp 1 -> 0 over
// closure_time then held at 0, window 0..4, 513 samples).
FullResult simulateOriginal(double closure_time, double compliance);

// Segmented API ------------------------------------------------------------

// First segment: supplies the original-range accumulator compliance; the
// pipe starts from the uniform initial state h=0, qv=1.
SegmentResult runFirstSegment(double compliance, const SegmentSpec& spec);

// Continuation: `state_b64` is the token returned by a previous segment (from
// any process).  Every wave history needed for the lagged reservoir
// reflection is carried inside it.
SegmentResult runContinuation(const std::string& state_b64,
                              const SegmentSpec& spec);

// Request/response JSON glue shared by the HTTP server, CLI and C ABI.
// `request` is a parsed JSON object (the server builds one from query strings
// for GET requests).  Returns the response body and sets `http_status`
// (200 on success, 4xx on a client error); WhError is thrown for bad input.
std::string buildFullResponse(const whjson::Value& request, int& http_status);
std::string buildSegmentResponse(const whjson::Value& request, int& http_status);

// Convenience: parse a JSON request string and run the corresponding builder.
std::string handleFullJson(const std::string& request_json, int& http_status);
std::string handleSegmentJson(const std::string& request_json, int& http_status);

const char* versionString();

}  // namespace wh

// C ABI for bench linking (C, Python ctypes, other runtimes).  Every returned
// pointer is owned by the caller and must be released with wh_free.  On error
// the returned JSON is {"error": "..."} and *http_status is 4xx.
extern "C" {
char* wh_full_json(const char* request_json, int* http_status);
char* wh_segment_json(const char* request_json, int* http_status);
void wh_free(void* pointer);
const char* wh_version(void);
}
