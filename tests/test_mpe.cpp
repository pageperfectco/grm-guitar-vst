// SPDX-License-Identifier: AGPL-3.0-or-later
//
// MPE (ROLI Seaboard): Glide bends the held note's string by the controller's pitch bend range, the master channel's
// bend adds to every note's, another channel's bend leaves it alone, Press sets its level down to its floor, the
// softest strike is lifted to the velocity floor, and a string wiggled hard stays finite.
#include <cmath>
#include <cstdio>
#include <vector>

#include "../core/engine.hpp"

using namespace grmg;
using namespace grmg::models;

static int failures = 0, checks = 0;
static void ok(const char *what, bool pass)
{
    ++checks;
    std::printf("%s  %s\n", pass ? "ok  " : "FAIL", what);
    if (!pass)
        ++failures;
}

// the fundamental between lo and hi Hz over [a, b) s: the best normalised autocorrelation, refined
static double pitch(const std::vector<float> &y, double sr, double a, double b, double lo, double hi)
{
    const size_t i0 = (size_t)(a * sr), i1 = (size_t)(b * sr);
    auto corr = [&](int lag)
    {
        double s = 0, e0 = 0, e1 = 0;
        for (size_t i = i0; i + lag < i1; ++i)
        {
            s += y[i] * y[i + lag];
            e0 += y[i] * y[i];
            e1 += y[i + lag] * y[i + lag];
        }
        return s / std::sqrt(std::max(e0 * e1, 1e-300));
    };
    const int l0 = (int)(sr / hi), l1 = (int)(sr / lo);
    int best = l0;
    double bc = -2;
    for (int l = l0; l <= l1; ++l)
    {
        const double c = corr(l);
        if (c > bc)
        {
            bc = c;
            best = l;
        }
    }
    const double cm = corr(best - 1), cp = corr(best + 1);
    const double d = 0.5 * (cm - cp) / std::max(cm - 2 * bc + cp, -1e9);
    return sr / (best + (std::isfinite(d) ? d : 0.0));
}

static double rms(const std::vector<float> &y, double sr, double a, double b)
{
    double s = 0;
    size_t n = 0;
    for (size_t i = (size_t)(a * sr); i < (size_t)(b * sr) && i < y.size(); ++i, ++n)
        s += (double)y[i] * y[i];
    return std::sqrt(s / std::max<size_t>(n, 1));
}

int main()
{
    const double sr = 48000;
    Settings settings;
    settings.sympathy = false; // the string alone: the open strings would ring their own pitch
    auto model = std::make_shared<Model>();
    model->solve(settings, sr, nullptr, true);
    Transport tr;

    // play A3 (220 Hz) on `channel`; `before` and `after` run on the engine before and after the note starts
    auto play = [&](int channel, auto before, auto after, double seconds = 1.0)
    {
        Engine g;
        g.prepare(sr);
        g.set_model(model.get());
        before(g);
        g.note_on(57, 0.8, channel);
        std::vector<float> y((size_t)(seconds * sr));
        for (size_t p = 0; p < y.size(); p += 256)
        {
            if (p == 256 * 4)
                after(g);
            g.render(y.data() + p, (int)std::min<size_t>(256, y.size() - p), tr);
        }
        return y;
    };
    auto none = [](Engine &) {};
    const double f0 = pitch(play(2, none, none), sr, 0.3, 0.8, 150, 400);
    std::printf("  unbent %.2f Hz\n", f0);
    ok("the note sounds near 220 Hz", std::abs(f0 / 220.0 - 1.0) < 0.02);

    // 48 semitones at full Glide (the Seaboard's default): 2 semitones is 2/48 of it
    const double up2 = pitch(play(2, none, [](Engine &g) { g.mpe_bend(2, 2.0 / 48.0); }), sr, 0.3, 0.8, 150, 400);
    std::printf("  bent +2: %.2f Hz (ratio %.4f, expected %.4f)\n", up2, up2 / f0, std::pow(2.0, 2.0 / 12.0));
    ok("Glide bends the string up 2 semitones", std::abs(up2 / f0 / std::pow(2.0, 2.0 / 12.0) - 1.0) < 0.004);

    const double down1 = pitch(play(2, none, [](Engine &g) { g.mpe_bend(2, -1.0 / 48.0); }), sr, 0.3, 0.8, 150, 400);
    ok("Glide bends it down a semitone", std::abs(down1 / f0 / std::pow(2.0, -1.0 / 12.0) - 1.0) < 0.004);

    const double range12 = pitch(play(2, [](Engine &g) { g.mpe.bend_range = 12; }, [](Engine &g) { g.mpe_bend(2, 1.0 / 12.0); }), sr, 0.3, 0.8, 150, 400);
    ok("the bend range follows the setting (12: one semitone per 1/12)", std::abs(range12 / f0 / std::pow(2.0, 1.0 / 12.0) - 1.0) < 0.004);

    const double before = pitch(play(2, [](Engine &g) { g.mpe_bend(2, 1.0 / 48.0); }, none), sr, 0.3, 0.8, 150, 400);
    ok("a bend sent before the note starts it bent", std::abs(before / f0 / std::pow(2.0, 1.0 / 12.0) - 1.0) < 0.004);

    const double other = pitch(play(2, none, [](Engine &g) { g.mpe_bend(3, 5.0 / 48.0); }), sr, 0.3, 0.8, 150, 400);
    ok("another channel's bend leaves the note alone", std::abs(other / f0 - 1.0) < 0.002);

    const double master = pitch(play(2, none, [](Engine &g) { g.mpe_bend(1, 1.0 / 48.0); }), sr, 0.3, 0.8, 150, 400);
    ok("the master channel's bend moves every note", std::abs(master / f0 / std::pow(2.0, 1.0 / 12.0) - 1.0) < 0.004);

    const double off = pitch(play(2, [](Engine &g) { g.mpe.on = false; }, [](Engine &g) { g.mpe_bend(2, 2.0 / 48.0); }), sr, 0.3, 0.8, 150, 400);
    ok("MPE off: Glide does nothing", std::abs(off / f0 - 1.0) < 0.002);

    // Press: released, the note falls to 45% (press 0.55); fully pressed it is as loud as without
    const auto plain = play(2, none, none);
    const auto light = play(2, none, [](Engine &g) { g.mpe_pressure(2, -1, 0.0); });
    const auto full = play(2, none, [](Engine &g) { g.mpe_pressure(2, -1, 1.0); });
    const double rl = rms(light, sr, 0.3, 0.6) / rms(plain, sr, 0.3, 0.6), rf = rms(full, sr, 0.3, 0.6) / rms(plain, sr, 0.3, 0.6);
    std::printf("  Press 0: %.3f, Press 1: %.3f of the plain note\n", rl, rf);
    ok("Press released: the note at its 45% floor", std::abs(rl - 0.45) < 0.03);
    ok("Press full: the note at its full level", std::abs(rf - 1.0) < 0.02);
    const auto poly = play(2, none, [](Engine &g) { g.mpe_pressure(2, 57, 0.0); });
    ok("polyphonic aftertouch on the note does the same", std::abs(rms(poly, sr, 0.3, 0.6) / rms(plain, sr, 0.3, 0.6) - 0.45) < 0.03);
    const auto elsewhere = play(2, none, [](Engine &g) { g.mpe_pressure(5, -1, 0.0); });
    ok("Press on another channel leaves it alone", std::abs(rms(elsewhere, sr, 0.3, 0.6) / rms(plain, sr, 0.3, 0.6) - 1.0) < 0.01);

    // the velocity floor
    {
        Engine g;
        ok("velocity floor: the softest strike is lifted", std::abs(g.mpe_velocity(0.0) - 0.24) < 1e-9 && std::abs(g.mpe_velocity(1.0) - 1.0) < 1e-9);
        g.mpe.on = false;
        ok("MPE off: velocity untouched", g.mpe_velocity(0.1) == 0.1);
    }

    // a string wiggled hard and fast (vibrato over the whole range) stays finite and sounding
    {
        Engine g;
        g.prepare(sr);
        g.set_model(model.get());
        g.note_on(64, 1.0, 4);
        std::vector<float> y((size_t)sr);
        bool finite = true;
        for (size_t p = 0; p < y.size(); p += 64)
        {
            g.mpe_bend(4, std::sin(p / sr * 2 * 3.14159265 * 7.0));
            g.render(y.data() + p, 64, tr);
            for (size_t i = p; i < p + 64; ++i)
                finite = finite && std::isfinite(y[i]);
        }
        ok("a hard, fast vibrato over the whole range stays finite", finite);
        ok("and still sounds", rms(y, sr, 0.5, 1.0) > 1e-6);
    }

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
