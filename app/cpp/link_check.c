/* Link check for the bench-facing C ABI of libwaterhammer.
 *
 * Build/run:  make linkcheck   (compiles this C program and runs it)
 *
 * Drives the JSON-in/JSON-out entry points exactly as a C test bench would
 * and reproduces the branch-A acceptance chain:
 *   C = 0 (accumulator removed)
 *   segment 1: 0 .. 0.25  valve flow 1 -> 0.5
 *   segment 2: 0.25 .. 0.5  valve flow 0.5 -> 0 (close fully)
 *   segment 3: 0.5 .. 2.125 hold flow 0
 *   h(2.125) must be 0.5.
 * Also checks the 4xx path for a request with neither compliance nor state.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern char* wh_full_json(const char* request_json, int* http_status);
extern char* wh_segment_json(const char* request_json, int* http_status);
extern void wh_free(void* pointer);
extern const char* wh_version(void);

static int contains(const char* hay, const char* needle) {
    return hay && needle && strstr(hay, needle) != NULL;
}

/* Copies the value of the first "state":"..." field into a malloc'd string. */
static char* extract_state(const char* body) {
    const char* key = "\"state\":\"";
    char* p = strstr(body, key);
    if (!p) return NULL;
    p += strlen(key);
    size_t len = strcspn(p, "\"");
    char* out = (char*)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, p, len);
    out[len] = '\0';
    return out;
}

static char* segment_request(const char* state, const char* tail) {
    /* tail is the JSON fragment after "state":"<token>", e.g.
       ',"duration":0.25,"target_flow":0}'.  Caller owns the result. */
    size_t cap = strlen(state) + strlen(tail) + 64;
    char* req = (char*)malloc(cap);
    if (!req) return NULL;
    snprintf(req, cap, "{\"state\":\"%s\"%s}", state, tail);
    return req;
}

int main(void) {
    int status = 0;
    printf("version: %s\n", wh_version());

    char* full = wh_full_json(
        "{\"closure_time\":0.5,\"compliance\":0.5}", &status);
    if (status != 200 || !full) {
        printf("FAIL wh_full_json status=%d body=%s\n", status,
               full ? full : "(null)");
        return 1;
    }
    if (!contains(full, "\"sample_count\":513") ||
        !contains(full, "0.76744")) {
        printf("FAIL full response missing expected fields/values\n");
        wh_free(full);
        return 1;
    }
    printf("ok   wh_full_json: 513 samples, benchmark pressure present\n");
    wh_free(full);

    /* Segment 1: first segment carries the original-range compliance. */
    char* s1 = wh_segment_json(
        "{\"compliance\":0,\"duration\":0.25,\"target_flow\":0.5}", &status);
    if (status != 200 || !s1) {
        printf("FAIL first segment status=%d\n%s\n", status, s1 ? s1 : "");
        return 1;
    }
    char* state1 = extract_state(s1);
    if (!state1 || strlen(state1) > 256 * 1024) {
        printf("FAIL state token missing or too large (len=%zu)\n",
               state1 ? strlen(state1) : 0);
        wh_free(s1);
        free(state1);
        return 1;
    }
    printf("ok   segment 1: state token %zu chars (<= 256 KiB)\n",
           strlen(state1));
    wh_free(s1);

    /* Segment 2: continuation carries only the previous state. */
    char* req2 = segment_request(state1,
                                 ",\"duration\":0.25,\"target_flow\":0");
    char* s2 = wh_segment_json(req2, &status);
    if (status != 200 || !s2) {
        printf("FAIL segment 2 status=%d\n%s\n", status, s2 ? s2 : "");
        free(req2);
        return 1;
    }
    char* state2 = extract_state(s2);
    printf("ok   segment 2: status 200, new state %zu chars\n",
           state2 ? strlen(state2) : 0);
    wh_free(s2);
    free(req2);
    free(state1);
    if (!state2) return 1;

    /* Segment 3: hold the now-zero flow until t = 2.125. */
    char* req3 = segment_request(state2,
                                 ",\"duration\":1.625,\"hold\":true");
    char* s3 = wh_segment_json(req3, &status);
    if (status != 200 || !s3) {
        printf("FAIL segment 3 status=%d\n%s\n", status, s3 ? s3 : "");
        free(req3);
        free(state2);
        return 1;
    }
    int okValue = contains(s3, "\"final_pressure\":0.5");
    printf("segment 3 final pressure fragment check: %s\n",
           okValue ? "found 0.5" : "NOT found");
    if (!okValue) {
        printf("FAIL h(2.125) != 0.5 through C ABI\nbody tail: %.400s\n",
               s3);
        wh_free(s3);
        free(req3);
        free(state2);
        return 1;
    }
    wh_free(s3);
    free(req3);
    free(state2);
    printf("ok   C ABI chain: h(2.125) = 0.5\n");

    /* Error path: no compliance and no state -> 4xx JSON error. */
    char* bad = wh_segment_json("{\"duration\":0.25}", &status);
    if (status != 400 || !bad || !contains(bad, "error")) {
        printf("FAIL expected 400 error, got status=%d body=%s\n", status,
               bad ? bad : "(null)");
        wh_free(bad);
        return 1;
    }
    printf("ok   missing compliance/state -> HTTP %d with error field\n",
           status);
    wh_free(bad);

    printf("C LINK CHECK PASSED\n");
    return 0;
}
