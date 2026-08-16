// Juno-60 style BBD chorus - LV2 plugin, stereo in / stereo out.
//
// Ported from peterall/junologue-chorus (MIT), which is itself built on Andy
// Harman's teardown of the hardware (pendragon-andyh/Juno60). A verbatim clone
// of the upstream sources is kept in upstream/ for diffing; nothing here is
// compiled from it, because its DSP primitives come from the Korg logue SDK.
//
// The structure, and where the stereo comes from:
//
//   in_l + in_r -> SoftLimit -> pre-LPF -> ONE delay line
//
// That single line is then read at four points per sample: two LFOs (chorus I
// at 0.513 Hz, chorus II at 0.863 Hz) each read a left tap at phase p and a
// right tap at phase 1-p. The left/right taps therefore sweep in OPPOSITE
// directions, which is the 180-degree counter-phase the hardware gets by
// inverting the modulation into its second BBD. All of the width comes from
// that, so summing the outputs to mono partially cancels the effect - feed both
// outputs somewhere.
//
// The mode gains pick which LFO is heard, matching the Juno's two buttons:
//
//     I      { 1.0,    0.0    }
//     I+II   { 0.7071, 0.7071 }
//     II     { 0.0,    1.0    }
//
// Two deliberate departures from upstream, both noted at the point they happen:
// the delay input is averaged rather than summed, and Rate/Depth are exposed as
// controls the hardware does not have. Both default to the authentic behaviour.

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <lv2/core/lv2.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define JUNO_URI "http://looperlative.com/plugins/juno_chorus"

// --- measured constants ----------------------------------------------------
// Upstream's delay_times[] and rates[]. Harman's measurements of the hardware
// give 0.513 Hz / 0.863 Hz and a 1.66-5.35 ms sweep, arrived at independently
// from the circuit; the two agree, which is why these numbers are trusted.
static const float TAP_L_MIN = 0.00154f, TAP_L_MAX = 0.00515f;
static const float TAP_R_MIN = 0.00151f, TAP_R_MAX = 0.00540f;

static const float LFO_HZ_I  = 0.513f;
static const float LFO_HZ_II = 0.863f;

// "the chips are effectively sampling at about 70kHz, a 12dB low-pass filter is
// used before the signal is sampled" - upstream comment. One pole each side
// here, as upstream: the pair is what gives the BBD its dullness.
static const float PRE_LPF_MIN_HZ  = 2000.0f,  PRE_LPF_MAX_HZ  = 23500.0f;
static const float POST_LPF_MIN_HZ = 6000.0f,  POST_LPF_MAX_HZ = 23500.0f;

static const float DEPTH_MAX = 2.0f;   // Depth port maximum, as a multiplier

static const float SQRT1_2F = 0.70710678f;

// Below this, one-pole state is snapped to zero. Without it a decaying filter
// tail drifts into denormals during silence, which on some ARM cores costs
// hundreds of cycles a sample for a signal nobody can hear.
static const float DENORMAL_FLOOR = 1e-25f;

enum {
    PORT_MODE = 0,
    PORT_TONE,
    PORT_MIX,
    PORT_RATE,
    PORT_DEPTH,
    PORT_INPUT_LEFT,
    PORT_INPUT_RIGHT,
    PORT_OUTPUT_LEFT,
    PORT_OUTPUT_RIGHT
};

// Upstream's stmlib borrowing (Emilie Gillet, MIT). Keeps a hot input from
// slamming the delay line without adding an audible knee at playing levels.
static inline float soft_limit(float x)
{
    return x * (27.0f + x * x) / (27.0f + 9.0f * x * x);
}

static inline float clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

// --- one-pole low-pass -----------------------------------------------------
// The logue SDK's BiQuad::setFOLP()/process_fo() reduced to the first-order
// section it actually is: bilinear transform of a single pole, k = tan(pi*fc/fs).
struct OnePole {
    float b0, a1;   // b1 == b0
    float x1, y1;

    void reset() { x1 = 0.0f; y1 = 0.0f; }

    void set_cutoff(float fc_norm)
    {
        // tan() blows up at Nyquist and goes negative past it. Upstream hard-codes
        // 48 kHz so it can never reach the limit; we cannot assume that, and the
        // 23500 Hz ceiling is already above Nyquist at 44.1 kHz.
        const float k = tanf((float)M_PI * clampf(fc_norm, 1e-5f, 0.49f));
        b0 = k / (1.0f + k);
        a1 = (k - 1.0f) / (k + 1.0f);
    }

    inline float process(float x)
    {
        float y = b0 * (x + x1) - a1 * y1;
        x1 = x;
        y1 = (fabsf(y) < DENORMAL_FLOOR) ? 0.0f : y;
        return y1;
    }
};

// --- unipolar triangle LFO -------------------------------------------------
struct TriLfo {
    float phase, w;

    void reset() { phase = 0.0f; }
    void set_rate(float hz, float sr) { w = hz / sr; }

    // 0 -> 1 -> 0 across the cycle.
    inline float step()
    {
        phase += w;
        if (phase >= 1.0f) phase -= 1.0f;
        const float t = phase * 2.0f;
        return (t < 1.0f) ? t : (2.0f - t);
    }
};

// --- delay line ------------------------------------------------------------
struct DelayLine {
    float* buf;
    uint32_t size, mask, pos;

    inline void write(float x)
    {
        buf[pos] = x;
        pos = (pos + 1) & mask;
    }

    // Catmull-Rom at `d` samples behind the write head.
    //
    // The read position is the write head MINUS the delay, so index and delay
    // run in opposite directions. The interpolation weight is the fractional
    // part of the delay and it weights toward the OLDER sample - get that
    // backwards and the energy lands on the wrong side of the read point.
    //
    // The -1 matters: write() leaves pos on the NEXT free slot, so the sample
    // just written - delay zero - is at pos-1, not pos. Without it every read is
    // a sample short, which is not audible but is exactly the sort of quiet
    // inaccuracy the centroid check in tools/test-dsp.c exists to catch.
    inline float read_frac(float d) const
    {
        const uint32_t i = (uint32_t)d;
        const float f = d - (float)i;
        const uint32_t base = pos - 1 - i;

        const float y0 = buf[(base + 1) & mask];   // delay i-1
        const float y1 = buf[(base    ) & mask];   // delay i
        const float y2 = buf[(base - 1) & mask];   // delay i+1
        const float y3 = buf[(base - 2) & mask];   // delay i+2

        return y1 + 0.5f * f * ((y2 - y0)
             + f * ((2.0f * y0 - 5.0f * y1 + 4.0f * y2 - y3)
             + f * (3.0f * (y1 - y2) + y3 - y0)));
    }
};

typedef struct {
    // Port buffers
    const float* mode;
    const float* tone;
    const float* mix;
    const float* rate;
    const float* depth;
    const float* input_left;
    const float* input_right;
    float* output_left;
    float* output_right;

    // State
    double sample_rate;
    DelayLine delay;
    float* delay_buffer;

    TriLfo lfo_i, lfo_ii;
    OnePole pre_lpf, post_lpf_l, post_lpf_r;

    // Ramped gains. Mode is a hard switch between gain pairs and Mix moves in
    // host-sized jumps, so both are ramped across the block rather than applied
    // at its edge.
    float gain_i, gain_ii, dry_gain, wet_gain;

    // Last values seen, so the filter coefficients are only recomputed when the
    // control actually moved.
    float last_tone, last_rate;
} JunoChorus;

static uint32_t next_pow2(uint32_t x)
{
    x--;
    x |= x >> 1;  x |= x >> 2;  x |= x >> 4;
    x |= x >> 8;  x |= x >> 16;
    return x + 1;
}

static void set_tone(JunoChorus* self, float fr)
{
    const float sr = (float)self->sample_rate;
    // Upstream maps the knob as fr*fr, which puts the useful part of the sweep
    // where the ear expects it rather than bunched at the top.
    const float f2 = fr * fr;

    self->pre_lpf.set_cutoff(
        (PRE_LPF_MIN_HZ + f2 * (PRE_LPF_MAX_HZ - PRE_LPF_MIN_HZ)) / sr);

    const float post = (POST_LPF_MIN_HZ + f2 * (POST_LPF_MAX_HZ - POST_LPF_MIN_HZ)) / sr;
    self->post_lpf_l.set_cutoff(post);
    self->post_lpf_r.set_cutoff(post);
}

static LV2_Handle instantiate(const LV2_Descriptor* descriptor, double rate,
                              const char* bundle_path,
                              const LV2_Feature* const* features)
{
    (void)descriptor; (void)bundle_path; (void)features;

    JunoChorus* self = (JunoChorus*)calloc(1, sizeof(JunoChorus));
    if (!self) return NULL;

    self->sample_rate = rate;

    // Size for the worst case the Depth control can reach: the sweep is centred
    // on the midpoint of the tap range, so at Depth 200% it extends a full range
    // either side. Plus three samples of headroom for the interpolator.
    const float centre = 0.5f * (TAP_R_MIN + TAP_R_MAX);
    const float span   = TAP_R_MAX - TAP_R_MIN;
    const float worst  = centre + span * (DEPTH_MAX * 0.5f);

    uint32_t need = (uint32_t)(worst * rate) + 4;
    if (need < 16) need = 16;

    self->delay.size = next_pow2(need);
    self->delay.mask = self->delay.size - 1;
    self->delay.pos = 0;
    self->delay_buffer = (float*)calloc(self->delay.size, sizeof(float));
    if (!self->delay_buffer) { free(self); return NULL; }
    self->delay.buf = self->delay_buffer;

    self->lfo_i.reset();
    self->lfo_ii.reset();
    self->lfo_i.set_rate(LFO_HZ_I, (float)rate);
    self->lfo_ii.set_rate(LFO_HZ_II, (float)rate);

    self->pre_lpf.reset();
    self->post_lpf_l.reset();
    self->post_lpf_r.reset();

    self->last_tone = 0.5f;
    self->last_rate = 1.0f;
    set_tone(self, 0.5f);

    // Mode I, 50% mix - the defaults declared in the TTL.
    self->gain_i = 1.0f;
    self->gain_ii = 0.0f;
    self->dry_gain = SQRT1_2F;
    self->wet_gain = SQRT1_2F;

    return (LV2_Handle)self;
}

static void connect_port(LV2_Handle instance, uint32_t port, void* data)
{
    JunoChorus* self = (JunoChorus*)instance;

    switch (port) {
    case PORT_MODE:         self->mode = (const float*)data; break;
    case PORT_TONE:         self->tone = (const float*)data; break;
    case PORT_MIX:          self->mix = (const float*)data; break;
    case PORT_RATE:         self->rate = (const float*)data; break;
    case PORT_DEPTH:        self->depth = (const float*)data; break;
    case PORT_INPUT_LEFT:   self->input_left = (const float*)data; break;
    case PORT_INPUT_RIGHT:  self->input_right = (const float*)data; break;
    case PORT_OUTPUT_LEFT:  self->output_left = (float*)data; break;
    case PORT_OUTPUT_RIGHT: self->output_right = (float*)data; break;
    default: break;
    }
}

static void activate(LV2_Handle instance)
{
    JunoChorus* self = (JunoChorus*)instance;

    memset(self->delay_buffer, 0, self->delay.size * sizeof(float));
    self->delay.pos = 0;
    self->lfo_i.reset();
    self->lfo_ii.reset();
    self->pre_lpf.reset();
    self->post_lpf_l.reset();
    self->post_lpf_r.reset();
}

static void run(LV2_Handle instance, uint32_t n_samples)
{
    JunoChorus* self = (JunoChorus*)instance;

    // Hosts do call run(0), and the block-length gain ramp below would divide
    // by it.
    if (n_samples == 0) return;

    const float* const in_l = self->input_left;
    const float* const in_r = self->input_right;
    float* const out_l = self->output_left;
    float* const out_r = self->output_right;

    const float sr = (float)self->sample_rate;

    const float tone  = clampf(*self->tone * 0.01f, 0.0f, 1.0f);
    const float mix   = clampf(*self->mix * 0.01f, 0.0f, 1.0f);
    const float rate  = clampf(*self->rate, 0.05f, 8.0f);
    const float depth = clampf(*self->depth * 0.01f, 0.0f, DEPTH_MAX);

    if (tone != self->last_tone) { set_tone(self, tone); self->last_tone = tone; }
    if (rate != self->last_rate) {
        self->lfo_i.set_rate(LFO_HZ_I * rate, sr);
        self->lfo_ii.set_rate(LFO_HZ_II * rate, sr);
        self->last_rate = rate;
    }

    // Mode is an integer port; round rather than truncate so a host that hands
    // us 0.9999 for "1" does not select the mode below.
    int mode = (int)(*self->mode + 0.5f);
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;

    const float tgt_i  = (mode == 0) ? 1.0f : (mode == 1 ? SQRT1_2F : 0.0f);
    const float tgt_ii = (mode == 2) ? 1.0f : (mode == 1 ? SQRT1_2F : 0.0f);

    // Equal-power dry/wet, so Mix at noon is -3 dB on both - upstream's "sweet
    // Juno sound" position.
    const float tgt_dry = sqrtf(1.0f - mix);
    const float tgt_wet = sqrtf(mix);

    // Ramp the four gains linearly across the block and land exactly on the
    // target at the end of it.
    //
    // An exponential smoother would be the obvious choice and is wrong here: in
    // float it STALLS short of its target, because once the increment falls
    // below half an ULP of the accumulator it rounds away entirely. That leaves
    // a permanent error around 6e-5 - enough that "Mix 0" is not quite dry, which
    // the passthrough check in tools/test-dsp.c fails on.
    const float inv_n = 1.0f / (float)n_samples;
    const float step_i   = (tgt_i   - self->gain_i)   * inv_n;
    const float step_ii  = (tgt_ii  - self->gain_ii)  * inv_n;
    const float step_dry = (tgt_dry - self->dry_gain) * inv_n;
    const float step_wet = (tgt_wet - self->wet_gain) * inv_n;

    float gain_i = self->gain_i, gain_ii = self->gain_ii;
    float dry_gain = self->dry_gain, wet_gain = self->wet_gain;

    // Sweep centre and half-span per tap, in samples.
    const float cl = 0.5f * (TAP_L_MIN + TAP_L_MAX) * sr;
    const float hl = 0.5f * (TAP_L_MAX - TAP_L_MIN) * sr * depth;
    const float cr = 0.5f * (TAP_R_MIN + TAP_R_MAX) * sr;
    const float hr = 0.5f * (TAP_R_MAX - TAP_R_MIN) * sr * depth;

    // The interpolator reads one sample either side, so never let the read
    // position touch the write head or run off the end of the line.
    const float d_min = 1.0f;
    const float d_max = (float)(self->delay.size - 3);

    for (uint32_t i = 0; i < n_samples; i++) {
        gain_i   += step_i;
        gain_ii  += step_ii;
        dry_gain += step_dry;
        wet_gain += step_wet;

        const float dry_l = in_l[i];
        const float dry_r = in_r[i];

        // DEPARTURE FROM UPSTREAM: it sums the input pair (a+b). That suits the
        // Korg, whose pair is a real stereo signal, but here a mono guitar is
        // normally patched to both inputs, and summing would hand the delay
        // twice the level and push soft_limit() into audible compression.
        // Averaging is unity for a correlated pair and for a single-side feed.
        self->delay.write(self->pre_lpf.process(soft_limit(0.5f * (dry_l + dry_r))));

        const float p1 = self->lfo_i.step();
        const float p2 = self->lfo_ii.step();

        // Left reads at p, right at 1-p: the counter-phase that makes the width.
        const float dl1 = clampf(cl + (p1 - 0.5f) * 2.0f * hl, d_min, d_max);
        const float dr1 = clampf(cr + (0.5f - p1) * 2.0f * hr, d_min, d_max);
        const float dl2 = clampf(cl + (p2 - 0.5f) * 2.0f * hl, d_min, d_max);
        const float dr2 = clampf(cr + (0.5f - p2) * 2.0f * hr, d_min, d_max);

        const float wet_l = self->delay.read_frac(dl1) * gain_i
                          + self->delay.read_frac(dl2) * gain_ii;
        const float wet_r = self->delay.read_frac(dr1) * gain_i
                          + self->delay.read_frac(dr2) * gain_ii;

        out_l[i] = dry_l * dry_gain + self->post_lpf_l.process(wet_l) * wet_gain;
        out_r[i] = dry_r * dry_gain + self->post_lpf_r.process(wet_r) * wet_gain;
    }

    // Store the targets rather than the accumulated values: n additions of
    // step accumulate rounding, and the whole point of the linear ramp is that
    // the steady state is exact.
    self->gain_i = tgt_i;
    self->gain_ii = tgt_ii;
    self->dry_gain = tgt_dry;
    self->wet_gain = tgt_wet;
}

static void deactivate(LV2_Handle instance) { (void)instance; }

static void cleanup(LV2_Handle instance)
{
    JunoChorus* self = (JunoChorus*)instance;
    if (!self) return;
    free(self->delay_buffer);
    free(self);
}

static const void* extension_data(const char* uri) { (void)uri; return NULL; }

static const LV2_Descriptor descriptor = {
    JUNO_URI,
    instantiate,
    connect_port,
    activate,
    run,
    deactivate,
    cleanup,
    extension_data
};

extern "C" LV2_SYMBOL_EXPORT
const LV2_Descriptor* lv2_descriptor(uint32_t index)
{
    return (index == 0) ? &descriptor : NULL;
}
