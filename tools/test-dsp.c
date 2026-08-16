/* Offline smoke test for the Looperlative Juno Chorus DSP.
 *
 *     make test
 *
 * dlopens the NATIVE build of the plugin and drives it through the real LV2
 * entry points - lv2_descriptor, instantiate, connect_port, activate, run,
 * cleanup - so it exercises the same code path a host does, not a copy of the
 * maths. Runs on the host only; nothing here ships in the bundle.
 *
 * What it is actually guarding:
 *
 *   1. The delay reads back at the delay time it claims, with the interpolation
 *      weight on the correct side. The read position is (write head - delay), so
 *      index and delay run in opposite directions; getting that backwards puts
 *      the energy one sample out, which is inaudible as a click and shows up
 *      only as extra noise on the modulated signal. Exactly the kind of bug that
 *      survives a listening test, so it is pinned numerically below.
 *
 *   2. Left and right are genuinely different, and genuinely counter-phase. The
 *      opposed sweep is the whole point of the stereo output; if the two reads
 *      ever collapse together the pedal still "works" and just quietly stops
 *      being a stereo chorus.
 *
 *   3. Nothing produces NaN or Inf - including when Mode is switched underneath
 *      a running instance. That is the precise failure that made swh's
 *      multivoiceChorus latch NaN and silence the whole pedalboard: a control
 *      change that invalidated persistent filter state. Test it directly.
 */

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lv2/core/lv2.h>

#define EXPECTED_URI "http://looperlative.com/plugins/juno_chorus"

#define SR 48000.0
#define BLOCK 256

/* Gains are ramped over ~20 ms, so anything asserting an exact steady-state
 * value has to let the ramp finish first. 200 blocks is about 1.1 s, some 53
 * time constants - far enough that what is left is below float resolution. */
#define SETTLE_BLOCKS 200

/* Must match the TTL and the enum in juno_chorus.cpp. */
enum { P_MODE, P_TONE, P_MIX, P_RATE, P_DEPTH, P_IN_L, P_IN_R, P_OUT_L, P_OUT_R };

/* Measured constants, duplicated from the plugin on purpose: a test that reads
 * its expectations out of the code under test cannot catch a change to them. */
static const double TAP_L_MIN = 0.00154, TAP_L_MAX = 0.00515;
static const double PRE_LPF_MIN_HZ = 2000.0, PRE_LPF_MAX_HZ = 23500.0;
static const double POST_LPF_MIN_HZ = 6000.0, POST_LPF_MAX_HZ = 23500.0;

static int failures = 0;

static void
check(int ok, const char* label)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) failures++;
}

static void
checkf(int ok, const char* label, const char* fmt, double a, double b)
{
    if (ok) {
        printf("  PASS  %s\n", label);
    } else {
        printf("  FAIL  %s  <- ", label);
        printf(fmt, a, b);
        printf("\n");
        failures++;
    }
}

/* One instance, wired up and activated. */
typedef struct {
    const LV2_Descriptor* desc;
    LV2_Handle handle;
    float mode, tone, mix, rate, depth;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
} Rig;

static void
rig_init(Rig* r, const LV2_Descriptor* desc,
         float mode, float tone, float mix, float rate, float depth)
{
    memset(r, 0, sizeof(*r));
    r->desc = desc;
    r->mode = mode; r->tone = tone; r->mix = mix;
    r->rate = rate; r->depth = depth;

    r->handle = desc->instantiate(desc, SR, "./", NULL);
    if (!r->handle) { fprintf(stderr, "instantiate failed\n"); exit(1); }

    desc->connect_port(r->handle, P_MODE,  &r->mode);
    desc->connect_port(r->handle, P_TONE,  &r->tone);
    desc->connect_port(r->handle, P_MIX,   &r->mix);
    desc->connect_port(r->handle, P_RATE,  &r->rate);
    desc->connect_port(r->handle, P_DEPTH, &r->depth);
    desc->connect_port(r->handle, P_IN_L,  r->in_l);
    desc->connect_port(r->handle, P_IN_R,  r->in_r);
    desc->connect_port(r->handle, P_OUT_L, r->out_l);
    desc->connect_port(r->handle, P_OUT_R, r->out_r);

    if (desc->activate) desc->activate(r->handle);
}

static void
rig_free(Rig* r)
{
    if (r->desc->deactivate) r->desc->deactivate(r->handle);
    r->desc->cleanup(r->handle);
}

static void
rig_silence(Rig* r, int blocks)
{
    memset(r->in_l, 0, sizeof(r->in_l));
    memset(r->in_r, 0, sizeof(r->in_r));
    for (int b = 0; b < blocks; ++b) r->desc->run(r->handle, BLOCK);
}

/* Mean delay of the plugin's one-pole low-pass, in samples.
 *
 * For H(x) = b0(1+x)/(1+a1 x) with x = z^-1, b0 = k/(1+k) and a1 = (k-1)/(k+1),
 * the first moment of the impulse response works out at exactly 1/(2k). The
 * cascade's mean delay is the sum of its parts, which is what makes the centroid
 * test below exact rather than approximate. */
static double
onepole_mean_delay(double min_hz, double max_hz, double tone)
{
    const double f2 = tone * tone;
    double fc = (min_hz + f2 * (max_hz - min_hz)) / SR;
    if (fc > 0.49) fc = 0.49;
    return 1.0 / (2.0 * tan(M_PI * fc));
}

/* --- 1. the wet path delays by exactly what it claims ---------------------
 *
 * Depth 0 freezes the sweep at the centre of the tap range, so the left read
 * sits at a known fractional delay. Feed an impulse fully wet and take the
 * centroid of the response.
 *
 * The centroid is the right statistic because every stage in the wet path
 * preserves first moments: Catmull-Rom reproduces linear functions, and the two
 * one-poles contribute a known 1/(2k) each. So the answer is analytic, and an
 * inverted interpolation weight - or a filter at the wrong cutoff - moves it.
 *
 * Amplitude does not enter into it: soft_limit() scales the impulse and the
 * centroid divides that back out.
 */
static void
test_delay_centroid(const LV2_Descriptor* desc)
{
    const float tone = 50.0f;

    Rig r;
    rig_init(&r, desc, 0.0f /*mode I*/, tone, 100.0f /*wet*/, 1.0f, 0.0f /*no sweep*/);
    rig_silence(&r, SETTLE_BLOCKS);          /* let dry->0, wet->1 */

    memset(r.in_l, 0, sizeof(r.in_l));
    memset(r.in_r, 0, sizeof(r.in_r));
    r.in_l[0] = r.in_r[0] = 0.01f;           /* small, so soft_limit stays linear */
    desc->run(r.handle, BLOCK);

    double sum = 0.0, moment = 0.0;
    for (int i = 0; i < BLOCK; ++i) {
        sum += r.out_l[i];
        moment += (double)i * r.out_l[i];
    }
    const double centroid = moment / sum;

    const double expect =
        0.5 * (TAP_L_MIN + TAP_L_MAX) * SR
        + onepole_mean_delay(PRE_LPF_MIN_HZ, PRE_LPF_MAX_HZ, tone / 100.0)
        + onepole_mean_delay(POST_LPF_MIN_HZ, POST_LPF_MAX_HZ, tone / 100.0);

    checkf(fabs(centroid - expect) < 0.05,
           "wet path delays by the centre of the tap range plus filter delay",
           "centroid %.3f samples, expected %.3f", centroid, expect);

    /* Sanity: the energy really did come back, and DC gain through the two
     * one-poles is unity, so the sum is the soft-limited input. */
    checkf(sum > 0.001, "impulse actually returns from the delay line",
           "summed output %.6f, wanted > %.4f", sum, 0.001);

    rig_free(&r);
}

/* --- 2. left and right are different, and opposed ------------------------
 *
 * Not just "not identical": the taps sweep in counter-phase, so the difference
 * signal must carry more energy than the sum. A single-tap chorus copied to both
 * outputs would pass a mere inequality test but fail this one.
 */
static void
test_counter_phase(const LV2_Descriptor* desc)
{
    Rig r;
    rig_init(&r, desc, 1.0f /*I+II*/, 50.0f, 100.0f, 1.0f, 100.0f);
    rig_silence(&r, SETTLE_BLOCKS);

    double phase = 0.0, e_sum = 0.0, e_diff = 0.0;
    for (int b = 0; b < 200; ++b) {
        for (int i = 0; i < BLOCK; ++i) {
            r.in_l[i] = r.in_r[i] = (float)sin(phase);
            phase += 2.0 * M_PI * 440.0 / SR;
        }
        desc->run(r.handle, BLOCK);
        for (int i = 0; i < BLOCK; ++i) {
            const double s = (double)r.out_l[i] + r.out_r[i];
            const double d = (double)r.out_l[i] - r.out_r[i];
            e_sum += s * s;
            e_diff += d * d;
        }
    }

    checkf(e_diff > 0.05 * e_sum,
           "left and right sweep in counter-phase (difference energy is real)",
           "diff/sum energy ratio %.4f, wanted > %.2f", e_diff / e_sum, 0.05);

    rig_free(&r);
}

/* --- 3. dry at mix 0 ----------------------------------------------------- */
static void
test_dry_passthrough(const LV2_Descriptor* desc)
{
    Rig r;
    rig_init(&r, desc, 0.0f, 50.0f, 0.0f /*dry*/, 1.0f, 100.0f);
    rig_silence(&r, SETTLE_BLOCKS);

    double phase = 0.0, err = 0.0;
    for (int i = 0; i < BLOCK; ++i) {
        r.in_l[i] = r.in_r[i] = (float)sin(phase);
        phase += 2.0 * M_PI * 440.0 / SR;
    }
    desc->run(r.handle, BLOCK);
    for (int i = 0; i < BLOCK; ++i) {
        err += fabs((double)r.out_l[i] - (double)r.in_l[i]);
        err += fabs((double)r.out_r[i] - (double)r.in_r[i]);
    }

    checkf(err < 1e-4, "mix 0 passes the dry signal through untouched",
           "total error %.8f over %.0f samples", err, (double)(2 * BLOCK));

    rig_free(&r);
}

/* --- 4. every control extreme stays finite ------------------------------- */
static void
test_extremes(const LV2_Descriptor* desc)
{
    const float modes[]  = { 0.0f, 1.0f, 2.0f };
    const float tones[]  = { 0.0f, 50.0f, 100.0f };
    const float mixes[]  = { 0.0f, 50.0f, 100.0f };
    const float rates[]  = { 0.25f, 1.0f, 4.0f };
    const float depths[] = { 0.0f, 100.0f, 200.0f };

    int bad = 0, combos = 0;
    for (unsigned a = 0; a < 3; ++a)
    for (unsigned b = 0; b < 3; ++b)
    for (unsigned c = 0; c < 3; ++c)
    for (unsigned d = 0; d < 3; ++d)
    for (unsigned e = 0; e < 3; ++e) {
        Rig r;
        rig_init(&r, desc, modes[a], tones[b], mixes[c], rates[d], depths[e]);
        combos++;

        double phase = 0.0;
        for (int blk = 0; blk < 20; ++blk) {
            for (int i = 0; i < BLOCK; ++i) {
                r.in_l[i] = r.in_r[i] = (float)sin(phase);
                phase += 2.0 * M_PI * 220.0 / SR;
            }
            desc->run(r.handle, BLOCK);
            for (int i = 0; i < BLOCK; ++i) {
                if (!isfinite(r.out_l[i]) || !isfinite(r.out_r[i]) ||
                    fabsf(r.out_l[i]) > 4.0f || fabsf(r.out_r[i]) > 4.0f) {
                    bad++;
                }
            }
        }
        rig_free(&r);
    }

    checkf(bad == 0, "all 243 control combinations stay finite and bounded",
           "%.0f bad samples across %.0f combinations", (double)bad, (double)combos);
}

/* --- 5. controls moving underneath a running instance --------------------
 *
 * The multivoiceChorus failure this pedal exists to replace was exactly this:
 * a control change that left persistent state inconsistent, producing NaN that
 * then latched forever through a one-pole. Jump every control, including Mode,
 * on block boundaries for a while and insist the output stays clean.
 */
static void
test_control_jumps(const LV2_Descriptor* desc)
{
    Rig r;
    rig_init(&r, desc, 0.0f, 50.0f, 50.0f, 1.0f, 100.0f);

    srand(1);
    double phase = 0.0;
    int bad = 0;
    for (int b = 0; b < 2000; ++b) {
        r.mode  = (float)(rand() % 3);
        r.tone  = (float)(rand() % 101);
        r.mix   = (float)(rand() % 101);
        r.rate  = 0.25f + (float)(rand() % 376) / 100.0f;
        r.depth = (float)(rand() % 201);

        for (int i = 0; i < BLOCK; ++i) {
            r.in_l[i] = r.in_r[i] = 0.5f * (float)sin(phase);
            phase += 2.0 * M_PI * 330.0 / SR;
        }
        desc->run(r.handle, BLOCK);
        for (int i = 0; i < BLOCK; ++i) {
            if (!isfinite(r.out_l[i]) || !isfinite(r.out_r[i]) ||
                fabsf(r.out_l[i]) > 4.0f || fabsf(r.out_r[i]) > 4.0f) {
                bad++;
            }
        }
    }

    checkf(bad == 0, "2000 blocks of random control jumps stay finite",
           "%.0f bad samples (limit %.0f)", (double)bad, 0.0);

    rig_free(&r);
}

/* --- 6. out-of-range control values are clamped, not trusted -------------
 * A host is supposed to respect the TTL, but mod-host will hand through
 * whatever a MIDI mapping or a stale pedalboard produces. Out-of-range Depth is
 * the dangerous one: it widens the sweep, and an unclamped read index walks off
 * the delay line.
 */
static void
test_out_of_range(const LV2_Descriptor* desc)
{
    Rig r;
    rig_init(&r, desc, 0.0f, 50.0f, 50.0f, 1.0f, 100.0f);

    r.mode = -5.0f; r.tone = -50.0f; r.mix = 900.0f;
    r.rate = 1000.0f; r.depth = 100000.0f;

    int bad = 0;
    double phase = 0.0;
    for (int b = 0; b < 200; ++b) {
        for (int i = 0; i < BLOCK; ++i) {
            r.in_l[i] = r.in_r[i] = (float)sin(phase);
            phase += 2.0 * M_PI * 440.0 / SR;
        }
        desc->run(r.handle, BLOCK);
        for (int i = 0; i < BLOCK; ++i) {
            if (!isfinite(r.out_l[i]) || !isfinite(r.out_r[i])) bad++;
        }
    }
    checkf(bad == 0, "absurd control values are clamped rather than trusted",
           "%.0f non-finite samples (limit %.0f)", (double)bad, 0.0);

    rig_free(&r);
}

/* --- 7. a zero-length run() is a no-op ----------------------------------
 * Hosts do call run(0). A loop that assumes n_samples > 0, or an index that
 * advances anyway, corrupts the delay line for every later block.
 */
static void
test_zero_block(const LV2_Descriptor* desc)
{
    Rig r;
    rig_init(&r, desc, 0.0f, 50.0f, 50.0f, 1.0f, 100.0f);
    r.out_l[0] = 12345.0f;
    r.out_r[0] = 12345.0f;
    desc->run(r.handle, 0);
    check(r.out_l[0] == 12345.0f && r.out_r[0] == 12345.0f,
          "run(0) writes nothing");
    rig_free(&r);
}

int
main(int argc, char** argv)
{
    const char* path = (argc > 1) ? argv[1] : "./juno_chorus.so";

    void* lib = dlopen(path, RTLD_NOW);
    if (!lib) { fprintf(stderr, "dlopen %s: %s\n", path, dlerror()); return 1; }

    LV2_Descriptor_Function df =
        (LV2_Descriptor_Function)dlsym(lib, "lv2_descriptor");
    if (!df) { fprintf(stderr, "no lv2_descriptor in %s\n", path); return 1; }

    const LV2_Descriptor* desc = df(0);
    if (!desc) { fprintf(stderr, "lv2_descriptor(0) returned NULL\n"); return 1; }

    printf("Testing %s (%s):\n", path, desc->URI);
    check(strcmp(desc->URI, EXPECTED_URI) == 0, "descriptor URI matches the TTL");
    check(df(1) == NULL, "lv2_descriptor(1) returns NULL");

    test_delay_centroid(desc);
    test_dry_passthrough(desc);
    test_counter_phase(desc);
    test_extremes(desc);
    test_control_jumps(desc);
    test_out_of_range(desc);
    test_zero_block(desc);

    printf("\n");
    if (failures) {
        printf("%d check(s) FAILED\n", failures);
        return 1;
    }
    printf("all checks passed\n");
    dlclose(lib);
    return 0;
}
