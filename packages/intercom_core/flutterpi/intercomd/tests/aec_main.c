/*
 * A separate binary from the main unit tests, because it links speexdsp,
 * which the protocol library does not need and a machine without it must
 * still build the rest.
 */
#include "test.h"
#include "syncn/aec.h"
#include "syncn/dsp.h"
#include <math.h>

int syncn_tests_run = 0;
int syncn_tests_failed = 0;
const char *syncn_current_suite = "";

void suite_return(void);
void suite_denoise(void);

static void suite_hardware(void)
{
    SUITE("hardware reference: eight-channel echo cancellation and double talk");
    enum { N = 160, FRAMES = 1500 };
    syncn_aec_tuning tune;
    syncn_aec_default_tuning(&tune);
    tune.echo_suppress_db = tune.echo_suppress_active_db = 0;
    /* Deliberately nonzero software delay: this API must bypass it. */
    syncn_aec *aec = syncn_aec_create_tuned(SYNCN_AEC_SPEEX, 8000, N, 200, 80, &tune);
    CHECK(aec != NULL);
    CHECK_EQ_INT(syncn_aec_active(aec), SYNCN_AEC_SPEEX);
    unsigned seed = 12345;
    int16_t history[256] = {0};
    unsigned pos = 0;
    double before = 0, after = 0, speech_energy = 0, speech_error = 0;
    for (int f = 0; f < FRAMES; f++) {
        int16_t capture[N * 8], near_end[N], reference[N], speech[N];
        for (int i = 0; i < N; i++, pos++) {
            seed = seed * 1664525u + 1013904223u;
            int16_t far = (int16_t)((int)(seed >> 16) - 32768) / 4;
            history[pos % 256] = far;
            int echo = history[(pos - 32) % 256] / 2 + history[(pos - 39) % 256] / 4;
            double t = (double)(f * N + i) / 8000;
            speech[i] = f >= 1200 ? (int16_t)(1800 * sin(2 * 3.141592653589793 * 173 * t)
                          * (0.6 + 0.4 * sin(2 * 3.141592653589793 * 4 * t))) : 0;
            for (int c = 0; c < 8; c++)
                capture[i * 8 + c] = c < 4 ? echo + speech[i] : c < 6 ? far : 0;
        }
        syncn_capture_split(capture, N, 8, 15, 48, near_end, reference);
        if (f >= 1000 && f < 1200)
            for (int i = 0; i < N; i++) before += (double)near_end[i] * near_end[i];
        syncn_aec_capture_with_ref(aec, near_end, reference, N);
        if (f >= 1000 && f < 1200)
            for (int i = 0; i < N; i++) after += (double)near_end[i] * near_end[i];
        if (f >= 1250)
            for (int i = 0; i < N; i++) {
                speech_energy += (double)speech[i] * speech[i];
                double error = near_end[i] - speech[i];
                speech_error += error * error;
            }
    }
    double erle = 10 * log10(before / (after + 1e-9));
    double snr = 10 * log10(speech_energy / (speech_error + 1e-9));
    printf("        hardware ERLE %.1f dB, near-end SNR %.1f dB\n", erle, snr);
    CHECK(erle >= 20);
    CHECK(snr >= 10);
    syncn_aec_destroy(aec);
}

int main(void)
{
    printf("SyncN echo canceller tests\n");

    suite_hardware();
    suite_return();
    suite_denoise();

    printf("\n%d checks, %d failed\n", syncn_tests_run, syncn_tests_failed);
    return syncn_tests_failed == 0 ? 0 : 1;
}
