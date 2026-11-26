#include "synth.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#define TWO_PI (2.0f * (float)M_PI)

// Minimalist, glassy panel audio synthesized from scratch and voiced for the
// small onboard speaker (16 kHz sample rate, steep roll-off below ~350 Hz):
// - Tracing: crisp crystalline start-of-trace chime settling into a whisper-
//   quiet, higher-pitched constant singing-glass shimmer (~582 / 1164 Hz,
//   no rising pitch while drawing).
// - Solved: electro-mechanical relay snap + bright glassy ignition flash +
//   rising electrical charge-up shimmer and warm backlit-panel glow, like an
//   illuminated panel lighting up.
// - Failed: brief, punchy hollow electrical power-down buzz as the panel
//   fizzles out.
// - Level switch: subtle glassy focus shimmer in the same harmonic family.
#define HUM_AMPLITUDE 1050.0f     // whisper-quiet steady shimmer while drawing (of 32767)
#define BLOOM_AMPLITUDE 4400.0f   // crisp crystalline chime when touching the start circle
#define HUM_HZ 582.0f             // constant high singing-glass pitch (~D5 + D6, never rises)
#define HUM_FADE_IN 0.0022f       // ~28 ms smooth swell on touch
#define HUM_FADE_OUT 0.0032f      // dissolves cleanly to silence within ~180 ms on lift
#define HUM_SILENT 0.001f

#define NOTE_AMPLITUDE 8000.0f
#define CUT_SAMPLES 64            // smooth fade-out when a new phrase interrupts an active one

static struct {
    bool hum_on;
    float hum_gain;
    float h1, h1b, h2, h2b;       // steady-pitch singing-glass tracing oscillators
    int bloom_pos, bloom_len;     // start-of-trace crystalline chime
    float b1, b2, b3, b3b;

    game_sound_t phrase;
    int phrase_pos, phrase_len;
    float p1, p2, p3, p4, p5, p6; // oscillator phases for phrases

    uint32_t rng;                 // deterministic PRNG for sparks, relay clicks, electric air
    float noise_lp;               // 1-pole low-pass state for warm air / grit
    float bp_x1, bp_x2, bp_y1, bp_y2;  // stable biquad band-pass state for electric sizzle

    bool next_waiting;
    game_sound_t next;
    int cut_left;
} s;

static float wrap(float phase)
{
    while (phase >= TWO_PI) {
        phase -= TWO_PI;
    }
    return phase;
}

static float white_noise(void)
{
    if (s.rng == 0) {
        s.rng = 0x12345678u;
    }
    s.rng ^= s.rng << 13;
    s.rng ^= s.rng >> 17;
    s.rng ^= s.rng << 5;
    return ((float)(s.rng & 0xFFFFu) / 32768.0f) - 1.0f;
}

static float lowpass_noise(float alpha)
{
    const float w = white_noise();
    s.noise_lp += alpha * (w - s.noise_lp);
    return s.noise_lp;
}

// Unconditionally stable unity-peak biquad band-pass filter for electric relay
// sparks and fluorescent glass ignition shimmer (safe up to Nyquist at 16 kHz).
static float bandpass_noise(float center_hz, float q)
{
    const float w0 = TWO_PI * center_hz / SYNTH_SAMPLE_RATE;
    const float sw = sinf(w0), cw = cosf(w0);
    const float alpha = sw / (2.0f * q);
    const float a0 = 1.0f + alpha;
    const float b0 = alpha / a0;
    const float a1 = (-2.0f * cw) / a0;
    const float a2 = (1.0f - alpha) / a0;

    const float x = white_noise();
    const float y = b0 * (x - s.bp_x2) - a1 * s.bp_y1 - a2 * s.bp_y2;
    s.bp_x2 = s.bp_x1;
    s.bp_x1 = x;
    s.bp_y2 = s.bp_y1;
    s.bp_y1 = y;
    return y;
}

static int phrase_duration_samples(game_sound_t sound)
{
    switch (sound) {
    case GAME_SOUND_SOLVED:
        return SYNTH_SAMPLE_RATE * 890 / 1000;  // relay snap + glass ignition + panel light-up glow
    case GAME_SOUND_FAILED:
        return SYNTH_SAMPLE_RATE * 500 / 1000;  // punchy hollow electrical power-down buzz
    case GAME_SOUND_LEVEL:
        return SYNTH_SAMPLE_RATE * 190 / 1000;  // subtle glassy focus shimmer
    default:
        return 0;
    }
}

void synth_hum_on(void)
{
    if (!s.hum_on) {
        s.bloom_pos = 0;
        s.bloom_len = SYNTH_SAMPLE_RATE * 360 / 1000;
        s.b1 = s.b2 = s.b3 = s.b3b = 0.0f;
    }
    s.hum_on = true;
}

void synth_hum_off(void)
{
    s.hum_on = false;
}

static void start_phrase(game_sound_t sound)
{
    s.phrase = sound;
    s.phrase_pos = 0;
    s.phrase_len = phrase_duration_samples(sound);
    s.p1 = s.p2 = s.p3 = s.p4 = s.p5 = s.p6 = 0.0f;
    s.bp_x1 = s.bp_x2 = s.bp_y1 = s.bp_y2 = 0.0f;
    s.next_waiting = false;
}

void synth_phrase(game_sound_t sound)
{
    if (s.phrase_pos < s.phrase_len) {
        s.next = sound;
        if (!s.next_waiting) {
            s.next_waiting = true;
            s.cut_left = CUT_SAMPLES;
        }
    } else {
        start_phrase(sound);
    }
}

bool synth_is_silent(void)
{
    return !s.hum_on && s.hum_gain < HUM_SILENT && s.phrase_pos >= s.phrase_len && !s.next_waiting;
}

static float render_phrase_sample(void)
{
    const float t = (float)s.phrase_pos / SYNTH_SAMPLE_RATE;
    const int attack = SYNTH_SAMPLE_RATE * 4 / 1000;
    float env = s.phrase_pos < attack ? (float)s.phrase_pos / attack : 1.0f;
    float out = 0.0f;

    switch (s.phrase) {
    case GAME_SOUND_SOLVED: {
        // 1. Tactile mechanical/electrical relay latch snap (0–55 ms):
        //    solid switch thud + crisp contact ping (1095 Hz).
        const float thud_hz = 175.0f + 95.0f * expf(-t * 55.0f);
        s.p1 = wrap(s.p1 + TWO_PI * thud_hz / SYNTH_SAMPLE_RATE);
        s.p2 = wrap(s.p2 + TWO_PI * 1095.0f / SYNTH_SAMPLE_RATE);
        const float thud = expf(-t * 34.0f) * (0.50f * sinf(s.p1) + 0.50f * sinf(2.0f * s.p1));
        const float ping = (1.0f - expf(-t * 260.0f)) * expf(-t * 50.0f) * sinf(s.p2);

        // 2. Bright backlit-panel ignition flash (10–380 ms):
        //    airy band-passed electric sizzle sweeping gently upward like a
        //    fluorescent/glass panel striking on, with a light silvery glint.
        const float flash_env = (1.0f - expf(-t * 150.0f)) * expf(-t * 8.2f);
        const float spark_hz = 2350.0f + 750.0f * (1.0f - expf(-t * 4.5f));
        const float spark = bandpass_noise(spark_hz, 2.4f) * flash_env;
        s.p3 = wrap(s.p3 + TWO_PI * 2640.0f / SYNTH_SAMPLE_RATE);
        s.p4 = wrap(s.p4 + TWO_PI * 2668.0f / SYNTH_SAMPLE_RATE);
        const float glint = flash_env * (0.55f * sinf(s.p3) + 0.45f * sinf(s.p4));

        // 3. Subtle rising electrical charge-up shimmer (80–890 ms):
        //    soft filament whine gliding upward (1850 -> 2350 Hz) as light fills the panel.
        float surge = 0.0f;
        if (t >= 0.07f) {
            const float dt = t - 0.07f;
            const float surge_hz = 1850.0f + 500.0f * (dt / 0.82f);
            s.p5 = wrap(s.p5 + TWO_PI * surge_hz / SYNTH_SAMPLE_RATE);
            const float surge_env = (1.0f - expf(-dt * 14.0f)) * expf(-dt * 3.4f);
            surge = surge_env * sinf(s.p5);
        }

        // 4. Warm backlit-panel electrical power-on glow settling underneath:
        //    energized 212 / 424 / 500 / 636 / 848 Hz lamp hum swelling in and fading out.
        float glow = 0.0f;
        if (t >= 0.03f) {
            const float dt = t - 0.03f;
            s.p6 = wrap(s.p6 + TWO_PI * 212.0f / SYNTH_SAMPLE_RATE);
            const float glow_env = (1.0f - expf(-dt * 15.0f)) * expf(-dt * 2.6f);
            const float lamp = 0.22f * sinf(s.p6) + 0.34f * sinf(2.0f * s.p6) +
                               0.18f * sinf(2.36f * s.p6) + 0.14f * sinf(3.0f * s.p6) +
                               0.12f * sinf(4.0f * s.p6);
            glow = glow_env * (lamp + 0.22f * lowpass_noise(0.22f));
        }

        out = 1.35f * (0.44f * thud + 0.34f * ping + 0.44f * spark +
                       0.08f * glint + 0.14f * surge + 1.12f * glow);
        break;
    }
    case GAME_SOUND_FAILED: {
        // Punchy, hollow electrical power-down buzz: tight dissonant cluster
        // with restrained sag (~18%) and filtered static as the panel fizzles out.
        const float base = 205.0f + 42.0f * expf(-t * 9.0f);
        s.p1 = wrap(s.p1 + TWO_PI * base / SYNTH_SAMPLE_RATE);
        s.p2 = wrap(s.p2 + TWO_PI * (base * 1.075f) / SYNTH_SAMPLE_RATE);  // minor-second electrical rub
        s.p3 = wrap(s.p3 + TWO_PI * (base * 1.414f) / SYNTH_SAMPLE_RATE);  // hollow tritone overtone

        const float thud_env = (1.0f - expf(-t * 140.0f)) * expf(-t * 22.0f);
        const float buzz_env = (1.0f - expf(-t * 45.0f)) * expf(-t * 7.5f);

        const float v1 = 0.35f * sinf(s.p1) + 0.45f * sinf(2.0f * s.p1) + 0.20f * sinf(3.0f * s.p1);
        const float v2 = 0.35f * sinf(s.p2) + 0.45f * sinf(2.0f * s.p2) + 0.20f * sinf(3.0f * s.p2);
        const float grit = lowpass_noise(0.24f);

        out = 1.75f * (0.55f * thud_env * (sinf(s.p3) + 0.55f * grit) +
                       0.92f * buzz_env * (0.50f * v1 + 0.38f * v2 + 0.12f * grit));
        break;
    }
    case GAME_SOUND_LEVEL: {
        // Subtle glassy focus shimmer in the same higher harmonic family (582 / 873 / 1164 Hz).
        s.p1 = wrap(s.p1 + TWO_PI * 582.0f / SYNTH_SAMPLE_RATE);
        s.p2 = wrap(s.p2 + TWO_PI * 873.0f / SYNTH_SAMPLE_RATE);
        s.p3 = wrap(s.p3 + TWO_PI * 1164.0f / SYNTH_SAMPLE_RATE);
        const float swell = (1.0f - expf(-t * 60.0f)) * expf(-t * 17.0f);
        out = 0.65f * swell * (0.42f * sinf(s.p1) + 0.34f * sinf(s.p2) + 0.24f * sinf(s.p3));
        break;
    }
    default:
        break;
    }

    // Fade the last 5 ms smoothly to zero so a phrase never ends with a step.
    const int tail = SYNTH_SAMPLE_RATE * 5 / 1000;
    const int left = s.phrase_len - s.phrase_pos;
    if (left < tail) {
        env *= (float)left / tail;
    }
    if (s.next_waiting) {
        env *= (float)s.cut_left / CUT_SAMPLES;
    }
    return NOTE_AMPLITUDE * env * out;
}

void synth_render(int16_t *samples, int count)
{
    for (int i = 0; i < count; i++) {
        float sample = 0.0f;

        // Tracing sound: whisper-quiet, higher-pitched constant singing-glass
        // shimmer (~582 / 1164 Hz, no pitch rise) introduced by a crisp glassy
        // activation chime when grabbing the start circle.
        const float rate = s.hum_on ? HUM_FADE_IN : HUM_FADE_OUT;
        s.hum_gain += ((s.hum_on ? 1.0f : 0.0f) - s.hum_gain) * rate;
        if (s.hum_on || s.hum_gain >= HUM_SILENT) {
            const float low = 0.62f * sinf(s.h1) + 0.38f * sinf(s.h1b);
            const float high = 0.56f * sinf(s.h2) + 0.44f * sinf(s.h2b);
            const float air = 0.04f * lowpass_noise(0.28f);
            sample += HUM_AMPLITUDE * s.hum_gain * (0.58f * low + 0.38f * high + air);

            s.h1 = wrap(s.h1 + TWO_PI * HUM_HZ / SYNTH_SAMPLE_RATE);
            s.h1b = wrap(s.h1b + TWO_PI * (HUM_HZ + 1.8f) / SYNTH_SAMPLE_RATE);
            s.h2 = wrap(s.h2 + TWO_PI * (HUM_HZ * 2.0f) / SYNTH_SAMPLE_RATE);
            s.h2b = wrap(s.h2b + TWO_PI * (HUM_HZ * 2.0f + 3.2f) / SYNTH_SAMPLE_RATE);

            if (s.bloom_pos < s.bloom_len) {
                const float bt = (float)s.bloom_pos / SYNTH_SAMPLE_RATE;
                const float benv = (1.0f - expf(-bt * 130.0f)) * expf(-bt * 9.5f);
                const float chime = 0.24f * sinf(s.b1) + 0.28f * sinf(s.b2) +
                                    0.30f * sinf(s.b3) + 0.14f * sinf(s.b3b) +
                                    0.04f * lowpass_noise(0.32f);
                sample += BLOOM_AMPLITUDE * s.hum_gain * benv * chime;

                s.b1 = wrap(s.b1 + TWO_PI * 440.0f / SYNTH_SAMPLE_RATE);
                s.b2 = wrap(s.b2 + TWO_PI * 760.0f / SYNTH_SAMPLE_RATE);
                s.b3 = wrap(s.b3 + TWO_PI * 940.0f / SYNTH_SAMPLE_RATE);
                s.b3b = wrap(s.b3b + TWO_PI * 943.5f / SYNTH_SAMPLE_RATE);
                s.bloom_pos++;
            }
        } else {
            s.hum_gain = 0.0f;
            s.bloom_pos = s.bloom_len;
        }

        if (s.phrase_pos < s.phrase_len) {
            sample += render_phrase_sample();
            s.phrase_pos++;
        }
        if (s.next_waiting && (--s.cut_left <= 0 || s.phrase_pos >= s.phrase_len)) {
            start_phrase(s.next);
        }

        if (sample > 32767.0f) sample = 32767.0f;
        if (sample < -32768.0f) sample = -32768.0f;
        samples[i] = (int16_t)sample;
    }
}
