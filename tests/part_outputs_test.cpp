// Copyright (C) 2026 Kevin H. Patterson
// SPDX-License-Identifier: BSD-3-Clause (see LICENSE)
// Part outputs (Synth::set_part_outputs, docs/ENGINE.md "Part outputs"): the selected parts
// render to their own stereo outputs; main + Σ parts is the plain render within float rounding;
// a routed part is absent from the main mix; mask changes apply at the next engine block
// boundary without losing or doubling a frame; with nothing selected the output is the plain
// render's, bit for bit.

#include <doctest/doctest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "hvyxg/synth.hpp"
#include "render/render_host.hpp"
#include "test_support.hpp"

namespace {

using hvyxg::Synth;
using Mask = std::uint64_t;

/// The identity's bound: |plain − (main + Σ parts)| per sample. Both sides add the same terms
/// (each voice's dry pair, the chains' and the effect returns) in a different order, so the
/// difference is float re-association only (docs/ENGINE.md, "Part outputs"): half an LSB of a
/// 16-bit sample is far above it for any song level.
constexpr double kSumTolerance = 1.0 / 131072.0;  // 2^-17

constexpr Mask bit(unsigned p) { return Mask{1} << p; }

/// What a run hands out: the main mix, and each part's output over the whole run (zero while the
/// part was not selected).
struct Run {
    std::vector<float> main;
    std::map<unsigned, std::vector<float>> parts;
};

using Step = std::function<void(test::Rig&, std::size_t chunk)>;
using MaskAt = std::function<Mask(std::size_t chunk)>;

/// Render `chunks` × `frames` through `rig`: `step` sends the chunk's messages first; with
/// `mask_at`, the chunk's part mask is set and the chunk rendered with part outputs, otherwise
/// with the plain `render`.
Run run(test::Rig& rig, std::size_t chunks, std::size_t frames, const Step& step, const MaskAt* mask_at) {
    Run out;
    out.main.assign(2 * chunks * frames, 0.0f);
    std::vector<float*> ptrs;
    for (std::size_t c = 0; c < chunks; ++c) {
        if (step) step(rig, c);
        float* main = out.main.data() + 2 * c * frames;
        if (!mask_at) {
            rig.synth.render(main, frames);
            continue;
        }
        rig.synth.set_part_outputs((*mask_at)(c));
        const Mask m = rig.synth.part_outputs();
        ptrs.clear();
        for (unsigned p = 0; p < 64; ++p) {
            if (!(m & bit(p))) continue;
            auto& v = out.parts[p];
            if (v.empty()) v.assign(out.main.size(), 0.0f);
            ptrs.push_back(v.data() + 2 * c * frames);
        }
        rig.synth.render(main, std::span<float* const>(ptrs), frames);
    }
    return out;
}

/// Largest |plain − (main + Σ parts)|.
double sum_error(const Run& plain, const Run& split) {
    double worst = 0;
    for (std::size_t i = 0; i < plain.main.size(); ++i) {
        double s = split.main[i];
        for (const auto& [p, v] : split.parts) s += v[i];
        worst = std::max(worst, std::fabs(s - static_cast<double>(plain.main[i])));
    }
    return worst;
}

double peak(const std::vector<float>& x, std::size_t a = 0, std::size_t b = 0) {
    if (b == 0) b = x.size();
    double m = 0;
    for (std::size_t i = a; i < b; ++i) m = std::max(m, static_cast<double>(std::fabs(x[i])));
    return m;
}

/// Five parts with every kind of processing: part 1 organ (reverb, chorus), part 2 strings
/// through an XG2.0 distortion block, part 3 organ through the variation (rotary speaker,
/// insertion connection) or, with `system_variation`, a delay in system connection that parts
/// 1, 3 and 10 send to, part 4 bass, part 10 drums with a part EQ boost.
void scene(test::Rig& r, bool system_variation) {
    r.xg({0x02, 0x01, 0x00, 0x01, 0x00});  // reverb Hall 1
    r.xg({0x02, 0x01, 0x20, 0x41, 0x00});  // chorus Chorus 1
    r.program(0, 16);
    r.program(1, 48);
    r.program(2, 17);
    r.program(3, 33);
    const std::uint8_t rev[] = {60, 30, 40, 20, 0, 0, 0, 0, 0, 70};
    const std::uint8_t cho[] = {40, 0, 20, 0, 0, 0, 0, 0, 0, 30};
    for (std::uint8_t ch = 0; ch < 10; ++ch) {
        r.cc(ch, 91, rev[ch]);
        r.cc(ch, 93, cho[ch]);
        r.cc(ch, 94, 0);
    }
    r.cc(0, 10, 30);
    r.cc(1, 10, 100);
    r.xg({0x03, 0x00, 0x00, 0x49, 0x00});  // insertion block 1: distortion
    r.xg({0x03, 0x00, 0x0C, 0x01});        //   on part 2
    if (system_variation) {
        r.xg({0x02, 0x01, 0x40, 0x05, 0x00});  // Delay L,C,R
        r.xg({0x02, 0x01, 0x5A, 0x01});        // system connection
        r.cc(0, 94, 50);
        r.cc(2, 94, 60);
        r.cc(9, 94, 40);
    } else {
        r.xg({0x02, 0x01, 0x40, 0x45, 0x00});  // Rotary speaker
        r.xg({0x02, 0x01, 0x5A, 0x00});        // insertion connection
        r.xg({0x02, 0x01, 0x5B, 0x02});        //   on part 3
    }
    r.xg({0x08, 0x09, 0x72, 0x4C});  // part 10: EQ bass gain +12 dB (superset part EQ)
    for (std::uint8_t k : {60, 64, 67}) r.note_on(0, k, 100);
    for (std::uint8_t k : {55, 62}) r.note_on(1, k, 100);
    for (std::uint8_t k : {48, 55}) r.note_on(2, k, 100);
}

/// The scene's moving parts: drums every 20 chunks, the bass re-struck every 30.
void beat(test::Rig& r, std::size_t c) {
    if (c % 20 == 0) {
        r.note_on(9, 36, 110);
        r.note_on(9, 42, 90);
        if (c % 40 == 20) r.note_on(9, 38, 100);
    }
    if (c % 30 == 0) {
        r.note_off(3, 36);
        r.note_on(3, 36, 100);
    }
}

std::unique_ptr<test::Rig> rig(std::shared_ptr<const hvyxg::Bank> b, std::size_t ports = 1) {
    auto o = test::Rig::options(std::move(b), 0);
    o.ports = ports;
    return std::make_unique<test::Rig>(o);
}

void check_identity(std::shared_ptr<const hvyxg::Bank> b, const std::string& name, bool system_variation) {
    // Chunks of 300 frames: not a multiple of either engine's block (128 / 64).
    const std::size_t chunks = 160, frames = 300;
    auto a = rig(b), s = rig(b);
    scene(*a, system_variation);
    scene(*s, system_variation);
    const Run plain = run(*a, chunks, frames, beat, nullptr);
    const MaskAt routed = [](std::size_t) { return bit(1) | bit(2) | bit(9); };
    const Run split = run(*s, chunks, frames, beat, &routed);
    const double err = sum_error(plain, split);
    const std::string what = name + (system_variation ? ", system variation" : ", insertion variation");
    MESSAGE(what << ": max |plain - (main + parts)| = " << err << ", plain peak " << peak(plain.main));
    CHECK(err <= kSumTolerance);
    // Each routed part sounds on its own output.
    for (unsigned p : {1u, 2u, 9u}) {
        CAPTURE(p);
        CHECK(peak(split.parts.at(p)) > 1e-3);
    }
}

/// One part sounding, sends 0: the main mix is exactly silent, the part's output is the plain
/// render bit for bit (the same terms added in the same order).
void check_alone(std::shared_ptr<const hvyxg::Bank> b, const char* name, std::uint8_t ch,
                 const std::function<void(test::Rig&)>& setup) {
    const std::size_t chunks = 60, frames = 300;
    const auto prepare = [&](test::Rig& r) {
        for (std::uint8_t c = 0; c < 16; ++c) {
            r.cc(c, 91, 0);
            r.cc(c, 93, 0);
            r.cc(c, 94, 0);
        }
        setup(r);
    };
    auto a = rig(b), s = rig(b);
    prepare(*a);
    prepare(*s);
    const Run plain = run(*a, chunks, frames, nullptr, nullptr);
    const MaskAt routed = [ch](std::size_t) { return bit(ch); };
    const Run split = run(*s, chunks, frames, nullptr, &routed);
    CAPTURE(name);
    CHECK(peak(plain.main) > 1e-3);
    CHECK(peak(split.main) == 0.0);
    CHECK(split.parts.at(ch) == plain.main);
}

} // namespace

TEST_CASE("part outputs: main + parts is the plain render") {
    HVYXG_NEED_TABLES();
    for (bool syxg50 : {true, false}) {
        const auto b = test::bank(syxg50);
        if (!b) continue;
        check_identity(b, syxg50 ? "S-YXG50" : "S-YXG2006LE", false);
        check_identity(b, syxg50 ? "S-YXG50" : "S-YXG2006LE", true);
    }
}

TEST_CASE("part outputs: a routed part is silent in the main mix and whole on its own output") {
    HVYXG_NEED_TABLES();
    for (bool syxg50 : {true, false}) {
        const auto b = test::bank(syxg50);
        if (!b) continue;
        const char* name = syxg50 ? "S-YXG50" : "S-YXG2006LE";
        check_alone(b, name, 0, [](test::Rig& r) {
            r.program(0, 16);
            for (std::uint8_t k : {60, 64, 67}) r.note_on(0, k, 100);
        });
        // Through an XG2.0 insertion block: the chain's output is the part's.
        check_alone(b, name, 4, [](test::Rig& r) {
            r.xg({0x03, 0x01, 0x00, 0x49, 0x00});
            r.xg({0x03, 0x01, 0x0C, 0x04});
            r.program(4, 29);
            for (std::uint8_t k : {52, 59}) r.note_on(4, k, 110);
        });
        // The variation as the part's insertion effect: its return is the part's.
        check_alone(b, name, 2, [](test::Rig& r) {
            r.xg({0x02, 0x01, 0x40, 0x45, 0x00});
            r.xg({0x02, 0x01, 0x5A, 0x00});
            r.xg({0x02, 0x01, 0x5B, 0x02});
            r.program(2, 17);
            for (std::uint8_t k : {48, 55}) r.note_on(2, k, 100);
        });
        // A drum part on a second port's part (part 17 = port 1, part 2 on channel 2).
        auto o = test::Rig::options(b, 0);
        o.ports = 2;
        const std::size_t chunks = 40, frames = 300;
        test::Rig a(o), s(o);
        const auto drums = [](test::Rig& r) {
            r.xg({0x08, 0x11, 0x07, 0x01});  // part 17: drum part
            for (std::uint8_t cc : {91, 93, 94}) r.synth.midi(std::vector<std::uint8_t>{0xB1, cc, 0}, 0, 1);
        };
        drums(a);
        drums(s);
        const Step hit = [](test::Rig& r, std::size_t c) {
            if (c % 10 == 0) r.synth.midi(std::vector<std::uint8_t>{0x91, 38, 110}, 0, 1);
        };
        const Run plain = run(a, chunks, frames, hit, nullptr);
        const MaskAt routed = [](std::size_t) { return bit(17); };
        const Run split = run(s, chunks, frames, hit, &routed);
        CAPTURE(name);
        CHECK(peak(plain.main) > 1e-3);
        CHECK(peak(split.main) == 0.0);
        CHECK(split.parts.at(17) == plain.main);
    }
}

TEST_CASE("part outputs: a mask change applies at the next engine block boundary") {
    HVYXG_NEED_TABLES();
    for (bool syxg50 : {true, false}) {
        const auto b = test::bank(syxg50);
        if (!b) continue;
        CAPTURE(syxg50);
        // A held organ chord on part 1 only, no sends: whatever of it is not in its output is in
        // the main mix.
        auto a = rig(b), s = rig(b);
        for (test::Rig* r : {a.get(), s.get()}) {
            for (std::uint8_t c = 0; c < 16; ++c) r->cc(c, 91, 0), r->cc(c, 93, 0), r->cc(c, 94, 0);
            r->program(0, 16);
            for (std::uint8_t k : {60, 64, 67}) r->note_on(0, k, 100);
        }
        const std::size_t frames = 100, chunks = 40;  // calls of 100 frames: rarely on a boundary
        const std::size_t bs = s->synth.block_size();
        // Selected from chunk 10 (frame 1000) to chunk 25 (frame 2500).
        const MaskAt mask = [](std::size_t c) { return c >= 10 && c < 25 ? bit(0) : 0; };
        const Run plain = run(*a, chunks, frames, nullptr, nullptr);
        const Run split = run(*s, chunks, frames, nullptr, &mask);
        CHECK(sum_error(plain, split) <= kSumTolerance);
        const std::vector<float>& own = split.parts.at(0);
        const std::size_t on = 1000, on_at = (on + bs - 1) / bs * bs;   // boundary after the change
        const std::size_t off = 2500;
        CAPTURE(on_at);
        REQUIRE(on_at > on);  // the change falls inside a block
        // Before the boundary the selected part's buffer is silent and the part is in the main
        // mix, exactly as plain; from it on the part is in its own buffer and the main mix silent.
        CHECK(peak(own, 0, 2 * on_at) == 0.0);
        CHECK(std::equal(split.main.begin(), split.main.begin() + 2 * on_at, plain.main.begin()));
        CHECK(peak(split.main, 2 * on_at, 2 * off) == 0.0);
        CHECK(std::equal(own.begin() + 2 * on_at, own.begin() + 2 * off, plain.main.begin() + 2 * on_at));
        // Deselected at frame 2500, inside a block rendered routed: from that frame on the main
        // mix carries the part (the rest of that block added back), and its buffer is gone.
        CHECK(peak(own, 2 * off) == 0.0);
        CHECK(std::equal(split.main.begin() + 2 * off, split.main.end(), plain.main.begin() + 2 * off));
    }
}

TEST_CASE("part outputs: unused, the plain render bit for bit; buffers missing mix into main") {
    HVYXG_NEED_TABLES();
    for (bool syxg50 : {true, false}) {
        const auto b = test::bank(syxg50);
        if (!b) continue;
        CAPTURE(syxg50);
        const std::size_t chunks = 80, frames = 300;
        auto a = rig(b), s = rig(b), m = rig(b), n = rig(b);
        for (test::Rig* r : {a.get(), s.get(), m.get(), n.get()}) scene(*r, true);
        const Run plain = run(*a, chunks, frames, beat, nullptr);
        // No selection: the part-output call is the plain render.
        const MaskAt none = [](std::size_t) { return Mask{0}; };
        const Run off = run(*s, chunks, frames, beat, &none);
        CHECK(off.parts.empty());
        CHECK(off.main == plain.main);
        // Parts selected but no buffers given: `render(out, frames)` and the part-output call with
        // an empty span both mix them into main.
        m->synth.set_part_outputs(bit(0) | bit(9));
        const Run mixed = run(*m, chunks, frames, beat, nullptr);
        CHECK(sum_error(plain, mixed) <= kSumTolerance);
        n->synth.set_part_outputs(bit(0) | bit(9));
        Run empty;
        empty.main.assign(plain.main.size(), 0.0f);
        for (std::size_t c = 0; c < chunks; ++c) {
            beat(*n, c);
            n->synth.render(empty.main.data() + 2 * c * frames, std::span<float* const>{}, frames);
        }
        CHECK(empty.main == mixed.main);
        // Bits beyond the parts are dropped.
        n->synth.set_part_outputs(~Mask{0});
        CHECK(n->synth.part_outputs() == 0xFFFFu);
    }
}

TEST_CASE("part outputs: the int32 render rounds each output as the float render's") {
    HVYXG_NEED_TABLES();
    const auto b = test::bank(true);
    if (!b) return;
    auto f = rig(b), i = rig(b);
    scene(*f, false);
    scene(*i, false);
    const Mask mask = bit(1) | bit(9);
    f->synth.set_part_outputs(mask);
    i->synth.set_part_outputs(mask);
    const std::size_t frames = 777;
    for (int round = 0; round < 20; ++round) {
        beat(*f, static_cast<std::size_t>(round) * 20);
        beat(*i, static_cast<std::size_t>(round) * 20);
        std::vector<float> fm(2 * frames), f1(2 * frames), f9(2 * frames);
        std::vector<std::int32_t> im(2 * frames), i1(2 * frames), i9(2 * frames);
        float* fp[] = {f1.data(), f9.data()};
        std::int32_t* ip[] = {i1.data(), i9.data()};
        f->synth.render(fm.data(), std::span<float* const>(fp), frames);
        i->synth.render(im.data(), std::span<std::int32_t* const>(ip), frames);
        const auto same = [](const std::vector<float>& x, const std::vector<std::int32_t>& y) {
            for (std::size_t k = 0; k < x.size(); ++k)
                if (static_cast<std::int32_t>(std::lrint(x[k] * 32768.0f)) != y[k]) return false;
            return true;
        };
        CHECK(same(fm, im));
        CHECK(same(f1, i1));
        CHECK(same(f9, i9));
    }
}

TEST_CASE("part outputs: the MU bank's second engine routes its parts too") {
    HVYXG_NEED_TABLES();
    auto f = test::asset_pair("HVYXG_MU_BIN", "tbl/mu1000/SXGMU1KX.TBL", "HVYXG_MU_DATA", "tbl/mu1000/SXGMU1KX.UPCM");
    if (!f) {
        MESSAGE("HVYXG_MU_BIN / HVYXG_MU_DATA not set: skipped");
        return;
    }
    hvyxg::BankOptions bo;
    bo.enable_mu = true;
    const auto b = hvyxg::load_bank(f->bin, f->data, hvyxg::Model::Auto, test::bank_options(bo));
    // 150 two-element string notes over parts 1..15 (more than engine A's 128 voices: engine B
    // takes the rest), no sends; part 1 routed. Its output is the plain render of part 1's notes
    // alone, main the rest, and part 1's notes reach engine B.
    const auto play = [](test::Rig& r, std::size_t c) {
        if (c >= 150) return;
        const auto ch = static_cast<std::uint8_t>(c % 15 == 9 ? 15 : c % 15);
        r.note_on(ch, static_cast<std::uint8_t>(40 + (c / 15) * 3 + ch), 100);
    };
    const auto setup = [](test::Rig& r) {
        for (std::uint8_t ch = 0; ch < 16; ++ch) {
            r.program(ch, 48);
            r.cc(ch, 91, 0);
            r.cc(ch, 93, 0);
            r.cc(ch, 94, 0);
        }
    };
    auto a = rig(b), s = rig(b);
    setup(*a);
    setup(*s);
    const std::size_t chunks = 300, frames = 256;
    const Run plain = run(*a, chunks, frames, play, nullptr);
    const MaskAt routed = [](std::size_t) { return bit(0); };
    const Run split = run(*s, chunks, frames, play, &routed);
    const double err = sum_error(plain, split);
    MESSAGE("MU bank: max |plain - (main + parts)| = " << err);
    CHECK(err <= kSumTolerance);
    CHECK(peak(split.parts.at(0)) > 1e-3);
    // Only part 1 playing (its notes spread over both engines once A is full): main silent.
    auto c = rig(b), d = rig(b);
    setup(*c);
    setup(*d);
    const Step solo = [](test::Rig& r, std::size_t k) {
        if (k < 150) r.note_on(0, static_cast<std::uint8_t>(20 + (k * 7) % 90), 100);
    };
    const Run p2 = run(*c, chunks, frames, solo, nullptr);
    const Run s2 = run(*d, chunks, frames, solo, &routed);
    CHECK(peak(s2.main) == 0.0);
    CHECK(s2.parts.at(0) == p2.main);
}

TEST_CASE("part outputs: a song's sum, every part routed or the drums alone") {
    HVYXG_NEED_TABLES();
    const std::string path = test::asset("HVYXG_PART_SONG", "midi/XG/BEATXG.mid");
    if (path.empty()) {
        MESSAGE("HVYXG_PART_SONG (else midi/XG/BEATXG.mid) not found: skipped");
        return;
    }
    std::string why;
    const auto song = render::read_song(path, why);
    REQUIRE(song);
    for (bool syxg50 : {true, false}) {
        const auto b = test::bank(syxg50);
        if (!b) continue;
        // The song's first 20 s, its events at their frames as render_yxg plays them.
        const std::size_t frames = 512, chunks = 20 * 44100 / frames;
        const auto play = [&](test::Rig& r, std::size_t c, std::size_t& next) {
            const std::uint64_t at = c * frames;
            for (; next < song->count(); ++next) {
                const midifile::Event& e = song->event(static_cast<std::uint32_t>(next));
                const std::uint64_t fr = render::frame_of(e.us, 44100);
                if (fr >= at + frames) break;
                r.synth.ump(std::span(e.ump, e.words), static_cast<std::uint32_t>(fr > at ? fr - at : 0));
            }
        };
        for (const Mask mask : {Mask{0xFFFF}, bit(9)}) {
            auto a = rig(b), s = rig(b);
            std::size_t na = 0, ns = 0;
            const Run plain = run(*a, chunks, frames, [&](test::Rig& r, std::size_t c) { play(r, c, na); }, nullptr);
            const MaskAt m = [mask](std::size_t) { return mask; };
            const Run split = run(*s, chunks, frames, [&](test::Rig& r, std::size_t c) { play(r, c, ns); }, &m);
            const double err = sum_error(plain, split);
            MESSAGE((syxg50 ? std::string("S-YXG50") : std::string("S-YXG2006LE")) << ", mask " << mask
                    << ": max |plain - (main + parts)| = " << err << ", plain peak " << peak(plain.main));
            CHECK(err <= kSumTolerance);
            CHECK(peak(split.parts.at(9)) > 1e-3);
        }
    }
}
