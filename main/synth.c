#include "synth.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#define TWO_PI (2.0f * (float)M_PI)

// Minimalist, glassy panel audio synthesized from scratch and voiced for the
// small onboard speaker (16 kHz sample rate, steep roll-off below ~350 Hz):
// - Tracing: subtle crystalline start-of-trace activation settling into a very
//   quiet, warm, constant-pitch glassy hum (no rising pitch while drawing).
// - Solved: crisp electrical contact snap blooming into a warm, luminous glass
//   chord that rings out calmly.
// - Failed: brief, muted hollow power-down buzz with a restrained electrical
//   sag (no cartoon pitch slide).
// - Level switch: soft glassy focus shimmer in the same harmonic family.
#define HUM_AMPLITUDE 1050.0f     // whisper-quiet steady hum while drawing (of 32767)
#define BLOOM_AMPLITUDE 2300.0f   // gentle activation swell when grabbing the start circle
#define HUM_HZ 392.0f             // warm constant-pitch fundamental (~G4, never rises)
#define HUM_FADE_IN 0.0020f       // ~30 ms smooth swell on touch
#define HUM_FADE_OUT 0.0032f      // dissolves cleanly to silence within ~180 ms on lift
#define HUM_SILENT 0.001f

#define NOTE_AMPLITUDE 8000.0f
#define CUT_SAMPLES 64            // smooth fade-out when a new phrase interrupts an active one

static struct {
    bool hum_on;
    float hum_gain;
    float h1, h1b, h2;            // steady-pitch warm glassy tracing oscillators
    int bloom_pos, bloom_len;     // start-of-trace crystalline activation bloom
    float b1, b2, b3;

    game_sound_t phrase;
    int phrase_pos, phrase_len;
    float p1, p2, p3, p4, p5;     // oscillator phases for phrases

    uint32_t rng;                 // deterministic PRNG for subtle filtered electrical air/grit
    float noise_lp;               // 1-pole low-pass state for gentle airy texture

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

// Deterministic filtered noise in [-1, 1] for subtle electrical air and tactile contact clicks.
static float filtered_noise(float alpha)
{
    if (s.rng == 0) {
        s.rng = 0x12345678u;
    }
    s.rng ^= s.rng << 13;
    s.rng ^= s.rng >> 17;
    s.rng ^= s.rng << 5;
    const float white = ((float)(s.rng & 0xFFFFu) / 32768.0f) - 1.0f;
    s.noise_lp += alpha * (white - s.noise_lp);
    return s.noise_lp;
}

static int phrase_duration_samples(game_sound_t sound)
{
    switch (sound) {
    case GAME_SOUND_SOLVED:
        return SYNTH_SAMPLE_RATE * 880 / 1000;  // contact snap + warm luminous glass chord
    case GAME_SOUND_FAILED:
        return SYNTH_SAMPLE_RATE * 480 / 1000;  // brief muted hollow power-down buzz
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
        s.bloom_len = SYNTH_SAMPLE_RATE * 300 / 1000;
        s.b1 = s.b2 = s.b3 = 0.0f;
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
    s.p1 = s.p2 = s.p3 = s.p4 = s.p5 = 0.0f;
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
    const int attack = SYNTH_SAMPLE_RATE * 5 / 1000;
    float env = s.phrase_pos < attack ? (float)s.phrase_pos / attack : 1.0f;
    float out = 0.0f;

    switch (s.phrase) {
    case GAME_SOUND_SOLVED: {
        // 1. Crisp, tactile electrical contact snap as the line locks into the exit.
        const float snap_env = (1.0f - expf(-t * 240.0f)) * expf(-t * 58.0f);
        const float air_snap = filtered_noise(0.32f) * snap_env;
        const float body_hz = 220.0f + 90.0f * expf(-t * 45.0f);
        s.p1 = wrap(s.p1 + TWO_PI * body_hz / SYNTH_SAMPLE_RATE);
        const float thump = expf(-t * 32.0f) * (0.55f * sinf(s.p1) + 0.45f * sinf(2.0f * s.p1));

        // 2. Warm, luminous glass chord (G4 + D5 + G5 + subtle D6 sheen with slow chorus)
        //    blooming immediately after contact and glowing smoothly to silence.
        s.p2 = wrap(s.p2 + TWO_PI * 392.0f / SYNTH_SAMPLE_RATE);
        s.p3 = wrap(s.p3 + TWO_PI * 587.3f / SYNTH_SAMPLE_RATE);
        s.p4 = wrap(s.p4 + TWO_PI * 785.6f / SYNTH_SAMPLE_RATE);
        s.p5 = wrap(s.p5 + TWO_PI * 1174.7f / SYNTH_SAMPLE_RATE);

        const float chord_env = (1.0f - expf(-t * 24.0f)) * expf(-t * 3.8f);
        const float sheen_env = (1.0f - expf(-t * 36.0f)) * expf(-t * 6.0f);
        const float chord = 0.36f * sinf(s.p2) + 0.32f * sinf(s.p3) + 0.24f * sinf(s.p4);
        const float sheen = 0.24f * sinf(s.p5) + 0.06f * filtered_noise(0.22f);

        out = 2.6f * (0.36f * thump + 0.38f * air_snap + 1.18f * chord_env * chord + 0.56f * sheen_env * sheen);
        break;
    }
    case GAME_SOUND_FAILED: {
        // Brief, hollow, muted electrical power-down buzz: tight dissonant
        // cluster with a gentle restrained power-off sag (~18%, not a wide slide)
        // and dampened filtered static.
        const float base = 205.0f + 42.0f * expf(-t * 9.0f);
        s.p1 = wrap(s.p1 + TWO_PI * base / SYNTH_SAMPLE_RATE);
        s.p2 = wrap(s.p2 + TWO_PI * (base * 1.075f) / SYNTH_SAMPLE_RATE);  // minor-second electrical rub
        s.p3 = wrap(s.p3 + TWO_PI * (base * 1.414f) / SYNTH_SAMPLE_RATE);  // hollow tritone overtone

        const float thud_env = (1.0f - expf(-t * 140.0f)) * expf(-t * 22.0f);
        const float buzz_env = (1.0f - expf(-t * 45.0f)) * expf(-t * 7.8f);

        // 2nd harmonics keep the muted low buzz audible on the tiny speaker.
        const float v1 = 0.35f * sinf(s.p1) + 0.45f * sinf(2.0f * s.p1) + 0.20f * sinf(3.0f * s.p1);
        const float v2 = 0.35f * sinf(s.p2) + 0.45f * sinf(2.0f * s.p2) + 0.20f * sinf(3.0f * s.p2);
        const float grit = filtered_noise(0.24f);

        out = 3.2f * (0.55f * thud_env * (sinf(s.p3) + 0.55f * grit) +
                      0.92f * buzz_env * (0.50f * v1 + 0.38f * v2 + 0.12f * grit));
        break;
    }
    case GAME_SOUND_LEVEL: {
        // Subtle glassy focus shimmer (G4 + D5 + light air).
        s.p1 = wrap(s.p1 + TWO_PI * 392.0f / SYNTH_SAMPLE_RATE);
        s.p2 = wrap(s.p2 + TWO_PI * 587.3f / SYNTH_SAMPLE_RATE);
        s.p3 = wrap(s.p3 + TWO_PI * 589.5f / SYNTH_SAMPLE_RATE);
        const float swell = (1.0f - expf(-t * 60.0f)) * expf(-t * 17.0f);
        out = 0.62f * swell * (0.38f * sinf(s.p1) + 0.34f * sinf(s.p2) + 0.28f * sinf(s.p3));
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

        // Tracing sound: whisper-quiet, warm constant-pitch glassy hum (no pitch rise)
        // with a soft crystalline activation bloom when touching the start circle.
        const float rate = s.hum_on ? HUM_FADE_IN : HUM_FADE_OUT;
        s.hum_gain += ((s.hum_on ? 1.0f : 0.0f) - s.hum_gain) * rate;
        if (s.hum_on || s.hum_gain >= HUM_SILENT) {
            const float warm = 0.56f * sinf(s.h1) + 0.24f * sinf(s.h1b) + 0.15f * sinf(s.h2);
            const float air = 0.05f * filtered_noise(0.18f);
            sample += HUM_AMPLITUDE * s.hum_gain * (warm + air);

            s.h1 = wrap(s.h1 + TWO_PI * HUM_HZ / SYNTH_SAMPLE_RATE);
            s.h1b = wrap(s.h1b + TWO_PI * (HUM_HZ + 1.3f) / SYNTH_SAMPLE_RATE);
            s.h2 = wrap(s.h2 + TWO_PI * (HUM_HZ * 2.0f) / SYNTH_SAMPLE_RATE);

            if (s.bloom_pos < s.bloom_len) {
                const float bt = (float)s.bloom_pos / SYNTH_SAMPLE_RATE;
                const float benv = (1.0f - expf(-bt * 110.0f)) * expf(-bt * 12.0f);
                const float chime = 0.36f * sinf(s.b1) + 0.36f * sinf(s.b2) +
                                    0.20f * sinf(s.b3) + 0.08f * filtered_noise(0.28f);
                sample += BLOOM_AMPLITUDE * s.hum_gain * benv * chime;

                s.b1 = wrap(s.b1 + TWO_PI * 392.0f / SYNTH_SAMPLE_RATE);
                s.b2 = wrap(s.b2 + TWO_PI * 587.3f / SYNTH_SAMPLE_RATE);
                s.b3 = wrap(s.b3 + TWO_PI * 987.8f / SYNTH_SAMPLE_RATE);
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
