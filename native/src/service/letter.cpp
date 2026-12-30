#include "service/letter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>

#include "core/fukidashi.hpp"
#include "core/pynum.hpp"
#include "core/pyconv.hpp"
#include "core/pyops.hpp"
#include "render/text/balloon_clean.hpp"
#include "render/text/lettering.hpp"
#include "service/pyfmt.hpp"
#include "service/result.hpp"
#include "service/text.hpp"

namespace genko::service::letter {

namespace {

Box head_of(const Figure& f) { return service::as_box(f.head); }
Box body_of(const Figure& f) { return service::as_box(f.body); }

const double kTailPastMm[2] = {3.0, 8.0};
constexpr double kFitPad = 0.15;  // balloons.FIT_PAD
constexpr double kHandPower = 2.6;

bool in(const std::string& value, std::initializer_list<const char*> names) {
    return std::any_of(names.begin(), names.end(), [&value](const char* name) { return value == name; });
}

bool ellipse_kind(const std::string& balloon) { return in(balloon, {"speech", "thought", "shout", "whisper"}); }
std::optional<double> spiked(const std::string& balloon) { return balloon == "shout" ? std::optional<double>(0.26) : std::nullopt; }
const char* const kJoined[] = {"speech", "rounded", "thought", "whisper"};

// balloons.hug_power and _hug_keep for the style letter gives them ({} or {"spike_depth": …}): the letters' oval
// (fuller than an ellipse for speech, thought and whisper) and its share of the box — for those the share whose box's
// true ellipse holds the oval (fukidashi@1, SPEC BALLOON-01: core::kOvalRoom)
double hug_power(const std::string& kind) { return in(kind, {"speech", "thought", "whisper"}) ? kHandPower : 2.0; }
double hug_keep(const std::string& kind, std::optional<double> spike) {
    if (kind == "shout") return 1 - core::py_max(0.05, core::py_min(0.6, spike.value_or(0.2))) - 0.02;
    if (in(kind, {"speech", "thought", "whisper"})) return core::kOvalRoom;
    return 1.0;
}

// balloons.block_points(rects, pad): the corners of the rectangles (x0, y0, x1, y1), pad out, around the block's
// middle, as numpy stacks them (every rectangle's (x0, y0), then (x1, y0), (x0, y1), (x1, y1)).
std::vector<std::array<double, 2>> block_points(const std::vector<std::array<double, 4>>& rects, double pad) {
    double min_x0 = rects[0][0];
    double max_x1 = rects[0][2];
    double min_y0 = rects[0][1];
    double max_y1 = rects[0][3];
    for (const auto& r : rects) {
        min_x0 = std::min(min_x0, r[0]);
        max_x1 = std::max(max_x1, r[2]);
        min_y0 = std::min(min_y0, r[1]);
        max_y1 = std::max(max_y1, r[3]);
    }
    const double cx = (min_x0 + max_x1) / 2;
    const double cy = (min_y0 + max_y1) / 2;
    std::vector<std::array<double, 2>> out;
    const auto x0 = [&](const auto& r) { return r[0] - pad - cx; };
    const auto y0 = [&](const auto& r) { return r[1] - pad - cy; };
    const auto x1 = [&](const auto& r) { return r[2] + pad - cx; };
    const auto y1 = [&](const auto& r) { return r[3] + pad - cy; };
    for (const auto& r : rects) out.push_back({x0(r), y0(r)});
    for (const auto& r : rects) out.push_back({x1(r), y0(r)});
    for (const auto& r : rects) out.push_back({x0(r), y1(r)});
    for (const auto& r : rects) out.push_back({x1(r), y1(r)});
    return out;
}

// np.geomspace(0.25, 4.0, 48) as the reference numpy computes it (its own log10 and power: kept as numbers)
const double kRatios[48] = {
    0x1.0000000000000p-2, 0x1.0f8e5b9be9bb2p-2, 0x1.200eb51dda99ap-2, 0x1.318fc0f7bb411p-2, 0x1.4421185b7b40dp-2, 0x1.57d3472185d94p-2,
    0x1.6cb7da877268cp-2, 0x1.82e170d4143bbp-2, 0x1.9a63c9eed9e31p-2, 0x1.b353d8f945082p-2, 0x1.cdc7d6fa29b26p-2, 0x1.e9d756ab57ed6p-2,
    0x1.03cdacbdaac53p-1, 0x1.139732eaf01e9p-1, 0x1.24564f6389c4fp-1, 0x1.3619ee8721709p-1, 0x1.48f1e4db6ff86p-1, 0x1.5ceefd2790643p-1,
    0x1.7223076ac5110p-1, 0x1.88a0e8bc049f3p-1, 0x1.a07cac2073d03p-1, 0x1.b9cb9467cd874p-1, 0x1.d4a42f1ea3872p-1, 0x1.f11e68a75a232p-1,
    0x1.07a9d0c5e3ddfp+0, 0x1.17af628d3bbe5p+0, 0x1.28ae30b1db299p+0, 0x1.3ab56055e54eap+0, 0x1.4dd5023481c86p+0, 0x1.621e20f2d70efp+0,
    0x1.77a2d04fb9a0ap+0, 0x1.8e763d3f98503p+0, 0x1.a6acbf0300acep+0, 0x1.c05be946f5c74p+0, 0x1.db9a9f5f40781p+0, 0x1.f88128abdb958p+0,
    0x1.0b94a31dd4871p+1, 0x1.1bd724dfdbcf1p+1, 0x1.2d1696f1c6614p+1, 0x1.3f6258101257fp+1, 0x1.52cab61055c84p+1, 0x1.6760fc68aca4ap+1,
    0x1.7d3783992a621p+1, 0x1.9461c1850b458p+1, 0x1.acf45aca36e9fp+1, 0x1.c70535268828bp+1, 0x1.e2ab8afb3efefp+1, 0x1.0000000000000p+2,
};

// np.linspace(-span, span, 9)
std::array<double, 9> linspace9(double span) {
    const double start = -span;
    const double step = (span - start) / 8;
    std::array<double, 9> out{};
    for (int i = 0; i < 9; ++i) out[i] = (step == 0 ? static_cast<double>(i) / 8 * (span - start) : static_cast<double>(i) * step) + start;
    out[8] = span;
    return out;
}

// |v| ** n as numpy raises an array to a float power (2.0 squares)
double power(double v, double n) {
    const double a = std::fabs(v);
    return n == 2.0 ? a * a : std::pow(a, n);
}

Box grow(const Box& box, double by) { return {box[0] - by, box[1] - by, box[2] + 2 * by, box[3] + 2 * by}; }

// letter._over: how far (mm, all sides together) a box runs past the panel's inner margin.
double over(const Box& box, const Box& rect) {
    const auto [x, y, w, h] = box;
    const auto [x0, y0, rw, rh] = rect;
    return (core::py_max(0.0, x0 + kMarginMm - x) + core::py_max(0.0, x + w - (x0 + rw - kMarginMm)) + core::py_max(0.0, y0 + kMarginMm - y) +
            core::py_max(0.0, y + h - (y0 + rh - kMarginMm)));
}

bool centre_in(const Box& box, const Box& rect) {
    const double cx = box[0] + box[2] / 2;
    const double cy = box[1] + box[3] / 2;
    return rect[0] <= cx && cx <= rect[0] + rect[2] && rect[1] <= cy && cy <= rect[1] + rect[3];
}

bool after(const Box& box, const std::optional<Box>& prev) {
    if (!prev) return true;
    const auto [x, y, w, h] = box;
    const auto [px, py, pw, ph] = *prev;
    (void)h;
    return x + w <= px + pw * 0.5 || y >= py + ph * 0.5;
}

bool touches_any(const Box& box, const std::vector<Box>& others, std::size_t count = static_cast<std::size_t>(-1)) {
    const Box grown = grow(box, kGapMm);
    for (std::size_t i = 0; i < others.size() && i < count; ++i) {
        if (overlap(grown, others[i]) > 0) return true;
    }
    return false;
}

std::optional<std::pair<Box, bool>> joined_spot(const Box& prev, std::array<double, 2> size, const Box& rect, const std::vector<Box>& placed,
                                                std::size_t placed_count, const std::vector<Figure>& figs, const Room& room) {
    const auto [px, py, pw, ph] = prev;
    const auto [bw, bh] = size;
    const double lap = 0.22 * core::py_min(pw, bw);
    const double x = px - bw + lap;
    for (const double share : {0.3, 0.2, 0.4, 0.1, 0.5, 0.0, 0.6}) {
        const Box box{x, py + ph * share, bw, bh};
        if (!centre_in(box, rect) || over(box, rect) > room.max_over_mm * 1.5) continue;
        if (touches_any(box, placed, placed_count)) continue;
        Room fewer = room;  // (the first balloon is the last placed)
        const std::size_t taken = room.taken != nullptr ? std::min(room.taken_count, room.taken->size()) : 0;
        fewer.taken_count = taken > 0 ? taken - 1 : 0;
        if (!fewer.allows(box)) continue;
        if (std::any_of(figs.begin(), figs.end(), [&box](const Figure& f) { return overlap(box, head_of(f)) > 0; })) continue;
        return std::pair<Box, bool>{box, false};
    }
    return std::nullopt;
}

bool obvious(const Box& box, const Figure& speaker, const std::vector<Figure>& figs, bool airy = false) {
    std::vector<const Figure*> others;
    for (const Figure& f : figs) {
        if (&f != &speaker) others.push_back(&f);
    }
    if (others.empty()) return false;
    const double near = gap(box, head_of(speaker));
    const double close_mm = airy ? 1.5 : 3.0;
    return near <= close_mm &&
           std::all_of(others.begin(), others.end(), [&](const Figure* f) { return gap(box, head_of(*f)) >= core::py_max(12.0, near + 10.0); });
}

std::optional<std::array<double, 2>> tail_of(const Box& box, const std::string& balloon, const Json& speaker_id, const std::vector<Figure>& figs,
                                             bool airy = false) {
    if (in(balloon, {"narration", "sfx", "aside", "none", "dotted_box", "tone_box", "fancy_box"}) || !core::py_truthy(speaker_id)) return std::nullopt;
    const auto fig = std::find_if(figs.begin(), figs.end(), [&](const Figure& f) { return core::py_equals(f.char_id, speaker_id); });
    if (fig == figs.end()) return std::nullopt;
    if (!in(balloon, {"thought", "shout", "electric"}) && obvious(box, *fig, figs, airy)) return std::nullopt;
    return tail_to(box, head_of(*fig), balloon);
}

std::optional<Json> offpanel_inward_tail(const Box& box, const Box& rect, const std::string& balloon, const Json& speaker_id,
                                         const std::vector<Figure>& figs) {
    if (!in(balloon, {"speech", "rounded", "capsule"}) || !core::py_truthy(speaker_id) || figs.empty()) return std::nullopt;
    const auto fig = std::find_if(figs.begin(), figs.end(), [&](const Figure& f) { return core::py_equals(f.char_id, speaker_id); });
    if (fig != figs.end()) return std::nullopt;  // speaker is on-panel
    const auto [x, y, w, h] = box;
    if (w < 12.0 || h < 14.0) return std::nullopt;
    const double cx = x + w * 0.5;
    const double cy = y + h * 0.5;
    // Place the inward notch (裏ツノ) on the outer off-screen shoulder away from the nearest on-panel listener,
    // angled onto the lower/upper diagonal shoulder where vertical diamond-broken text leaves generous white space.
    double listener_cx = rect[0] + rect[2] * 0.5;
    for (const Figure& f : figs) listener_cx = head_of(f)[0] + head_of(f)[2] * 0.5;
    const double side_sign = (cx >= listener_cx) ? 1.0 : -1.0;
    const double vert_sign = (cy <= rect[1] + rect[3] * 0.55) ? 0.42 : -0.42;
    const double norm = std::hypot(side_sign, vert_sign);
    const double ux = side_sign / norm;
    const double uy = vert_sign / norm;
    const double rx = std::max(1.0, w * 0.5);
    const double ry = std::max(1.0, h * 0.5);
    const double edge = 1.0 / std::max(1e-6, std::hypot(ux / rx, uy / ry));
    const double depth = std::clamp(std::min(w, h) * 0.13, 3.0, 3.8);
    const double tip_r = std::max(1.0, edge - depth);
    return Json::array({Json::object({{"to", Json::array({core::py_round(cx + ux * tip_r, 2), core::py_round(cy + uy * tip_r, 2)})},
                                      {"kind", "inward"},
                                      {"width_mm", 3.1}})});
}

std::vector<std::string> strings_of(const Json& value) {
    std::vector<std::string> out;
    for (const Json& item : core::iterate(value)) out.push_back(core::py_str(item));
    return out;
}

std::string joined(const std::vector<std::string>& parts, const std::string& with) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i ? with : "") + parts[i];
    return out;
}

Json template_shape(const Json& name) {
    const Json& known = layout::templates();
    if (name.is_string() && known.contains(name.get<std::string>())) return known[name.get<std::string>()];
    return Json::object();
}

std::vector<BalloonPlacement> title_placements(const std::string& slot, const Box& rect, const Json& bible, const Json& look) {
    const std::string title = core::py_strip(core::py_str(core::py_or(core::py_get(bible, "title"), Json(""))));
    if (title.empty()) return {};
    const auto [x, y, w, h] = rect;
    const double room = h - 2 * kMarginMm;
    const double count = static_cast<double>(std::max<std::size_t>(1, text::length(title)));
    const double em = core::py_max(6.0, std::min({kTitleMaxMm, room * 0.85 / count, w * 0.35}));
    Json scaled = look;
    scaled["scale"] = nullptr;
    Json style = look_style(scaled, "none");
    const Box title_box{x + w - kMarginMm - em * 1.1, y + kMarginMm, em * 1.1,
                        core::py_min(room, em * static_cast<double>(text::length(title)) * 1.02)};
    Json title_style = style;
    title_style["size_mm"] = core::py_round(em, 2);
    std::vector<BalloonPlacement> out;
    BalloonPlacement first;
    first.slot = slot;
    first.line_index = -1;
    first.text = title;
    first.balloon = "none";
    first.x_mm = core::py_round(title_box[0], 2);
    first.y_mm = core::py_round(title_box[1], 2);
    first.w_mm = core::py_round(title_box[2], 2);
    first.h_mm = core::py_round(title_box[3], 2);
    first.style = title_style;
    out.push_back(first);
    const std::string author = core::py_strip(core::py_str(core::py_or(core::py_get(bible, "author"), Json(""))));
    if (!author.empty()) {
        const double small = core::py_max(5.0, core::py_round(em / 3, 2));
        const double height = core::py_min(room, small * static_cast<double>(text::length(author)) * 1.02);
        Json author_style = Json::object();
        if (style.contains("font")) author_style["font"] = style["font"];
        author_style["size_mm"] = small;
        BalloonPlacement second;
        second.slot = slot;
        second.line_index = -2;
        second.text = author;
        second.balloon = "none";
        second.x_mm = core::py_round(title_box[0] - small * 1.4, 2);
        second.y_mm = core::py_round(title_box[1] + title_box[3] - height, 2);
        second.w_mm = core::py_round(small * 1.1, 2);
        second.h_mm = core::py_round(height, 2);
        second.style = author_style;
        out.push_back(second);
    }
    return out;
}

Box as_box(const layout::RectMm& r) { return {r[0].value(), r[1].value(), r[2].value(), r[3].value()}; }

}  // namespace

std::array<double, 4> ellipse_around(const std::vector<std::array<double, 2>>& points, double power_n) {
    const double n = power_n;
    double min_x = points[0][0], max_x = points[0][0], min_y = points[0][1], max_y = points[0][1];
    for (const auto& p : points) {
        min_x = std::min(min_x, p[0]);
        max_x = std::max(max_x, p[0]);
        min_y = std::min(min_y, p[1]);
        max_y = std::max(max_y, p[1]);
    }
    const double ptp_x = max_x - min_x;
    const double ptp_y = max_y - min_y;
    const double span_x = ptp_x != 0 ? ptp_x : 1.0;
    const double span_y = ptp_y != 0 ? ptp_y : 1.0;
    bool have = false;
    double best_area = 0, best_ratio = 0, best_b = 0;
    std::array<double, 2> best_off{0, 0};
    std::array<double, 2> centre{0, 0};
    for (const double step : {0.18, 0.05}) {
        const auto xs = linspace9(span_x * step);
        const auto ys = linspace9(span_y * step);
        std::vector<std::array<double, 2>> offs;
        for (int r = 0; r < 9; ++r) {
            for (int c = 0; c < 9; ++c) offs.push_back({centre[0] + xs[c], centre[1] + ys[r]});
        }
        for (const double ratio : kRatios) {
            std::size_t k = 0;
            double least = 0;
            for (std::size_t o = 0; o < offs.size(); ++o) {
                double need = -std::numeric_limits<double>::infinity();
                for (const auto& p : points) {
                    const double d = power((p[0] - offs[o][0]) / ratio, n) + power(p[1] - offs[o][1], n);
                    need = std::max(need, d);
                }
                if (o == 0 || need < least) {
                    least = need;
                    k = o;
                }
            }
            const double b = std::pow(least, 1 / n);
            const double area = ratio * b * b;
            if (!have || area < best_area) {
                have = true;
                best_area = area;
                best_ratio = ratio;
                best_b = b;
                best_off = offs[k];
            }
        }
        centre = best_off;
    }
    return {2 * best_ratio * best_b, 2 * best_b, best_off[0], best_off[1]};
}

namespace {

std::vector<std::string> split_utf8_chars(const std::string& s) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t len = 1;
        if ((c & 0x80) == 0) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > s.size()) len = s.size() - i;
        out.push_back(s.substr(i, len));
        i += len;
    }
    return out;
}

bool is_kinsoku_head(const std::string& ch) {
    for (const char* k : {"、", "。", "！", "？", "!",  "?",  "…",  "―",  "ー", "っ", "ゃ", "ゅ", "ょ", "ぁ", "ぃ", "ぅ", "ぇ",
                          "ぉ", "ッ", "ャ", "ュ", "ョ", "ァ", "ィ", "ゥ", "ェ", "ォ", "」", "』", "）", "】", "〉", "》", "・"}) {
        if (ch == k) return true;
    }
    return false;
}

bool is_kinsoku_tail(const std::string& ch) {
    for (const char* k : {"「", "『", "（", "【", "〈", "《"}) {
        if (ch == k) return true;
    }
    return false;
}

bool is_punct_break(const std::string& ch) {
    for (const char* k : {"、", "。", "！", "？", "!", "?", "」", "』", "）"}) {
        if (ch == k) return true;
    }
    return false;
}

bool is_particle_break(const std::string& ch) {
    for (const char* k : {"は", "が", "を", "に", "で", "と", "も", "へ", "ね", "よ", "な", "ぞ", "わ"}) {
        if (ch == k) return true;
    }
    return false;
}

bool is_paired_span(const std::string& a, const std::string& b) {
    if (a == "…" && b == "…") return true;
    if (a == "―" && b == "―") return true;
    const auto bang_q = [](const std::string& x) { return x == "!" || x == "?" || x == "！" || x == "？"; };
    if (bang_q(a) && bang_q(b)) return true;
    if (a.size() == 1 && b.size() == 1 && std::isdigit(static_cast<unsigned char>(a[0])) && std::isdigit(static_cast<unsigned char>(b[0]))) return true;
    return false;
}

}  // namespace

std::vector<std::string> diamond_breaks(const std::string& raw, std::size_t target_cols) {
    std::string flat;
    flat.reserve(raw.size());
    for (char c : raw) {
        if (c != '\n' && c != '\r') flat.push_back(c);
    }
    const std::vector<std::string> chars = split_utf8_chars(flat);
    const std::size_t n = chars.size();
    if (n == 0) return {};
    if (n <= 6 && target_cols < 2) return {flat};

    std::size_t base_cols = target_cols;
    if (base_cols < 2) {
        base_cols = n <= 13 ? 2 : n <= 23 ? 3 : n <= 34 ? 4 : 5;
    }
    base_cols = std::max(base_cols, (n + 13) / 14);  // keep every column within kMaxColumnChars (14)
    base_cols = std::min(base_cols, std::max<std::size_t>(1, n / 2));
    if (base_cols <= 1) return {flat};

    auto cut_penalty = [&](std::size_t i) -> double {
        if (i == 0 || i >= n) return 0.0;
        double pen = 0.0;
        const std::string& left = chars[i - 1];
        const std::string& right = chars[i];
        if (is_kinsoku_head(right)) pen += 120.0;
        if (is_kinsoku_tail(left)) pen += 120.0;
        if (is_paired_span(left, right)) pen += 90.0;
        if (is_punct_break(left) && !is_kinsoku_head(right)) pen -= 2.4;
        else if (is_particle_break(left) && !is_kinsoku_head(right) && !is_particle_break(right)) pen -= 1.6;
        return pen;
    };

    auto solve_for_cols = [&](std::size_t cols, double& out_score) -> std::vector<std::string> {
        std::vector<double> weights(cols, 1.0 / static_cast<double>(cols));
        if (cols == 2) {
            weights = {0.46, 0.54};
        } else if (cols == 3) {
            weights = {0.27, 0.46, 0.27};
        } else if (cols == 4) {
            weights = {0.20, 0.30, 0.30, 0.20};
        } else {
            double sum = 0.0;
            for (std::size_t c = 0; c < cols; ++c) {
                const double t = static_cast<double>(c) / static_cast<double>(cols - 1);
                weights[c] = 0.55 + 0.45 * std::sin(t * 3.14159265358979323846);
                sum += weights[c];
            }
            for (double& w : weights) w /= sum;
        }

        std::vector<double> ideal_cum(cols + 1, 0.0);
        for (std::size_t c = 0; c < cols; ++c) ideal_cum[c + 1] = ideal_cum[c] + weights[c] * static_cast<double>(n);

        constexpr double kInf = 1e18;
        std::vector<std::vector<double>> dp(cols + 1, std::vector<double>(n + 1, kInf));
        std::vector<std::vector<std::size_t>> prev(cols + 1, std::vector<std::size_t>(n + 1, 0));
        dp[0][0] = 0.0;

        for (std::size_t c = 1; c <= cols; ++c) {
            const double ideal_len = weights[c - 1] * static_cast<double>(n);
            const bool is_outer = (cols >= 3) && (c == 1 || c == cols);
            for (std::size_t i = c * 2; i <= n; ++i) {
                for (std::size_t j = (c - 1) * 2; j < i; ++j) {
                    if (dp[c - 1][j] >= kInf * 0.5) continue;
                    const std::size_t seg_len = i - j;
                    double cost = dp[c - 1][j];
                    if (seg_len < 2) cost += 200.0;   // never emit 1-char orphan columns
                    if (seg_len > 14) cost += 250.0;  // keep within lint::kMaxColumnChars (14)
                    const double diff_len = static_cast<double>(seg_len) - ideal_len;
                    const double diff_pos = static_cast<double>(i) - ideal_cum[c];
                    // Penalize outer columns bulging past ideal_len much harder so outer columns stay shorter than middle!
                    const double len_weight = (is_outer && diff_len > 0.3) ? 2.65 : 1.15;
                    cost += diff_len * diff_len * len_weight + diff_pos * diff_pos * 0.45;
                    if (i < n) cost += cut_penalty(i);
                    if (cost < dp[c][i]) {
                        dp[c][i] = cost;
                        prev[c][i] = j;
                    }
                }
            }
        }
        if (dp[cols][n] >= kInf * 0.5) {
            out_score = kInf;
            return {};
        }
        std::vector<std::size_t> bounds(cols + 1, 0);
        bounds[cols] = n;
        for (std::size_t c = cols; c >= 1; --c) bounds[c - 1] = prev[c][bounds[c]];

        std::vector<std::string> res;
        res.reserve(cols);
        std::vector<std::size_t> lens;
        lens.reserve(cols);
        for (std::size_t c = 0; c < cols; ++c) {
            std::string col;
            for (std::size_t k = bounds[c]; k < bounds[c + 1]; ++k) col += chars[k];
            if (!col.empty()) {
                lens.push_back(bounds[c + 1] - bounds[c]);
                res.push_back(std::move(col));
            }
        }
        out_score = dp[cols][n];
        // Extra non-diamond shape penalty if an outer column is strictly longer than all middle columns.
        if (lens.size() >= 3) {
            std::size_t max_mid = 0;
            for (std::size_t m = 1; m + 1 < lens.size(); ++m) max_mid = std::max(max_mid, lens[m]);
            if (lens.front() > max_mid) out_score += static_cast<double>(lens.front() - max_mid) * 7.5;
            if (lens.back() > max_mid) out_score += static_cast<double>(lens.back() - max_mid) * 7.5;
        }
        return res;
    };

    double best_score = 1e18;
    std::vector<std::string> out = solve_for_cols(base_cols, best_score);
    bool outer_bulge = false;
    if (out.size() >= 3) {
        std::size_t max_mid = 0;
        for (std::size_t m = 1; m + 1 < out.size(); ++m) max_mid = std::max(max_mid, text::length(out[m]));
        outer_bulge = text::length(out.front()) > max_mid || text::length(out.back()) > max_mid;
    }
    if ((target_cols == 0 || outer_bulge) && n >= 13 && base_cols + 1 <= std::min<std::size_t>(5, n / 2)) {
        double alt_score = 1e18;
        std::vector<std::string> alt = solve_for_cols(base_cols + 1, alt_score);
        if (!alt.empty() && alt_score + 2.5 < best_score) {
            out = std::move(alt);
        }
    }
    return out.empty() ? std::vector<std::string>{flat} : out;
}

Json auto_tcy_runs(const std::string& text, const Json& existing_runs) {
    Json out = existing_runs.is_array() ? existing_runs : Json::array();
    std::vector<std::string> seen;
    for (const Json& item : out) {
        if (item.is_array() && !item.empty() && item[0].is_string()) seen.push_back(item[0].get<std::string>());
    }
    const auto add_token = [&](const std::string& tok) {
        if (tok.empty() || std::find(seen.begin(), seen.end(), tok) != seen.end()) return;
        seen.push_back(tok);
        out.push_back(Json::array({tok, Json::object({{"tcy", true}})}));
    };

    // 1. Paired exclamation / question marks (ASCII and full-width).
    for (const char* pair_tok : {"!?", "?!", "!!", "??", "！？", "？！", "！！", "？？"}) {
        if (text.find(pair_tok) != std::string::npos) add_token(pair_tok);
    }
    // 2. Standalone 2-digit ASCII numbers (not part of 3+ digit sequences).
    for (std::size_t i = 0; i + 1 < text.size(); ++i) {
        const auto is_dig = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
        if (is_dig(text[i]) && is_dig(text[i + 1])) {
            const bool prev_dig = i > 0 && is_dig(text[i - 1]);
            const bool next_dig = (i + 2 < text.size()) && is_dig(text[i + 2]);
            if (!prev_dig && !next_dig) add_token(text.substr(i, 2));
        }
    }
    return out;
}

Json looks(const Json& bible) {
    Json out = Json::object();
    out["shout"] = Json::object({{"scale", 1.3}, {"weight", "bold"}});
    out["whisper"] = Json::object({{"scale", 0.8}, {"dash_style", "dots"}, {"border_mm", 0.24}, {"tail_width_mm", 3.0}});
    out["aside"] = Json::object({{"font", "hand"}, {"scale", 0.8}, {"weight", "bold"}});
    const Json lettering = core::py_or(core::py_get(core::py_or(bible, Json::object()), "lettering"), Json::object());
    for (const auto& [kind, look] : lettering.items()) {
        if (!look.is_object()) continue;
        Json merged = out.contains(kind) ? out[kind] : Json::object();
        for (const auto& [k, v] : look.items()) {
            if (!v.is_null()) merged[k] = v;
        }
        out[kind] = merged;
    }
    return out;
}

Json look_style(const Json& look, const std::string& balloon) {
    Json style = Json::object();
    if (core::truthy_at(look, "font")) style["font"] = core::py_str(look["font"]);
    if (core::truthy_at(look, "weight") && !(look["weight"].is_string() && look["weight"] == "normal")) style["weight"] = core::py_str(look["weight"]);
    const double scale = core::to_float(core::py_or(core::py_get(look, "scale"), Json(1.0)));
    if (balloon != "sfx" && std::abs(scale - 1.0) > 1e-3) style["size_mm"] = core::py_round(kEmMm * scale, 2);
    for (const char* key :
         {"pen_swell", "pen_taper", "pen_strokes", "pen_angle", "padding_em", "align", "auto_shrink", "border_mm", "dash_style", "tail_width_mm"}) {
        const Json val = core::py_get(look, key);
        if (!val.is_null()) style[key] = val;
    }
    return style;
}

std::string shape_for(const std::vector<std::string>& breaks, const Json& given, double em) {
    // (a kind that is said is kept, whatever the words: only a line that says none is given its shape here)
    if (!given.is_null()) return core::py_str(given);
    std::size_t columns = 0;
    std::size_t longest = 0;
    for (const std::string& b : breaks) {
        if (b.empty()) continue;
        ++columns;
        longest = std::max(longest, text::length(b));
    }
    (void)em;  // (one column: as wide as its letters are high)
    return columns == 1 && longest >= 5 ? std::string("capsule") : std::string("speech");
}

namespace {

// The words' block (w, h mm): its columns `em` wide and kLeading apart, as tall as the longest.
std::array<double, 2> block_size(const std::vector<std::string>& breaks, double em) {
    std::size_t count = 0;
    std::size_t longest = 0;
    for (const std::string& b : breaks) {
        if (b.empty()) continue;
        ++count;
        longest = std::max(longest, text::length(b));
    }
    if (count == 0) {
        count = 1;
        longest = 1;
    }
    const double n = static_cast<double>(count);
    return {em * n + em * kLeading * (n - 1), em * static_cast<double>(longest)};
}

// fukidashi@2: a symbol's box round a block of words (measure_styled) — of the shapes the symbol reads at (w / h from
// `narrow` to `flat`, thirteen of them), the smallest that holds the block with the fit's pad in the room the symbol
// leaves its letters, 2% to spare for the steps the renderer's fit moves them by.
std::array<double, 2> symbol_box(const std::string& kind, double text_w, double text_h, double em, int points, double inner,
                                 double fit_pad = kFitPad) {
    const double fit = em * fit_pad;
    const double block_a = (text_w + 2 * fit) / 2;
    const double block_b = (text_h + 2 * fit) / 2;
    const int n = points != 0 ? std::clamp(points, 4, 12) : (kind == "flower" ? 6 : 5);
    const double in = inner > 0 ? std::clamp(inner, 0.4, 0.95) : 0.62;
    const double narrow = kind == "heart" ? 0.95 : kind == "diamond" ? 0.6 : 0.85;
    const double flat = kind == "heart" ? 1.35 : kind == "diamond" ? 1.8 : 1.2;
    std::array<double, 2> best{0.0, 0.0};
    for (int step = 0; step <= 12; ++step) {
        const double shape = narrow + (flat - narrow) * step / 12.0;
        // (the symbol of a box `shape` times as wide as high: made as much bigger or smaller as its room needs to hold
        // the block, four times over — the block is moved up or down by shares of the box, so the box is the one it is
        // moved in)
        double b = 2 * block_b;
        bool made = true;
        for (int pass = 0; pass < 4 && made; ++pass) {
            const double a = b * shape;
            std::vector<std::array<double, 2>> room;
            for (const render::text::clean::P& p : render::text::clean::symbol_room(kind, render::text::clean::Box{-a, -b, a, b}, n, in)) room.push_back({p.x, p.y});
            made = room.size() >= 3;
            if (made) b *= render::text::symbol_gauge(room, a, b, block_a, block_b);
        }
        if (!made) continue;
        const std::array<double, 2> box{2 * b * shape * 1.02, 2 * b * 1.02};
        if (best[0] == 0.0 || box[0] * box[1] < best[0] * best[1]) best = box;
    }
    if (best[0] == 0.0) return {2 * block_a, 2 * block_b};
    return best;
}

}  // namespace

std::array<double, 2> measure(const std::vector<std::string>& breaks, const std::string& balloon, double em, int sides) {
    std::vector<std::string> cols;
    for (const std::string& b : breaks) {
        if (!b.empty()) cols.push_back(b);
    }
    if (cols.empty()) cols.push_back(" ");
    std::size_t longest = 0;
    for (const std::string& col : cols) longest = std::max(longest, text::length(col));
    const double count = static_cast<double>(cols.size());
    if (balloon == "sfx") return {kSfxEmMm * count, kSfxEmMm * static_cast<double>(longest)};
    const double text_w = em * count + em * kLeading * (count - 1);
    const double text_h = em * static_cast<double>(longest);
    if (ellipse_kind(balloon) || spiked(balloon)) {
        std::vector<std::array<double, 4>> rects;
        for (std::size_t i = 0; i < cols.size(); ++i) {  // (the first column on the right)
            const double x1 = text_w - static_cast<double>(i) * em * (1 + kLeading);
            rects.push_back({x1 - em, 0.0, x1, em * static_cast<double>(std::max<std::size_t>(1, text::length(cols[i])))});
        }
        const auto oval = ellipse_around(block_points(rects, em * kFitPad), hug_power(balloon));
        const double keep = hug_keep(balloon, spiked(balloon));
        return {oval[0] / keep, oval[1] / keep};
    }
    if (balloon == "capsule") {
        // (fukidashi@1: round ends on the block's narrow side, the block's corners a little way into them — the block
        // with the fit's pad round it, 0.3 em more beside it)
        const double fit = em * kFitPad;
        const double narrow = core::py_min(text_w, text_h);
        const double longer = core::py_max(text_w, text_h);
        const double radius = narrow / 2 + fit + em * 0.3;
        const double corner = narrow / 2 + fit;
        const double into = std::sqrt(radius * radius - corner * corner);  // (how far into a round end the corners reach)
        const double length = core::py_max(2 * radius, longer + 2 * fit + 2 * (radius - into));
        return text_w <= text_h ? std::array<double, 2>{2 * radius, length} : std::array<double, 2>{length, 2 * radius};
    }
    if (balloon == "polygon") {
        // (fukidashi@1: the block with the fit's pad round it, made as much bigger as puts its corners on the sides)
        const double fit = em * kFitPad;
        const double grow = polygon_room(sides);
        return {(text_w + 2 * fit) * grow, (text_h + 2 * fit) * grow};
    }
    if (core::is_symbol(balloon)) return symbol_box(balloon, text_w, text_h, em, 0, 0.0);  // (fukidashi@2: the kind's own points)
    double pad = in(balloon, {"none", "aside"}) ? 0.0 : em / 4;
    if (in(balloon, {"dotted_box", "tone_box", "fancy_box"})) pad *= 3;
    if (balloon == "electric") return {(text_w + 2 * pad) / 0.76, (text_h + 2 * pad) / 0.76};
    return {text_w + 2 * pad, text_h + 2 * pad};
}

double symbol_room(const std::string& kind, int points, double inner) {
    // (the symbol of a square box: how far past its room's sides the corners of a block as big as the box lie — the same
    // for a box of any shape, the symbol being stretched with it. 2% is left for the steps the renderer's fit moves the
    // letters by. The outlines come from render/libm_float and sqrt alone: the same bits everywhere)
    const double half = 1000.0;
    const int n = points != 0 ? std::clamp(points, 4, 12) : (kind == "flower" ? 6 : 5);
    const double in = inner > 0 ? std::clamp(inner, 0.4, 0.95) : 0.62;
    std::vector<std::array<double, 2>> room;
    for (const render::text::clean::P& p : render::text::clean::symbol_room(kind, render::text::clean::Box{-half, -half, half, half}, n, in)) {
        room.push_back({p.x, p.y});
    }
    if (room.size() < 3) return 1.0;
    return render::text::symbol_gauge(room, half, half) * 1.02;
}

std::array<double, 2> measure_styled(const std::vector<std::string>& breaks, const std::string& balloon, double em, const Json& style) {
    const auto number = [&style](std::string_view key) {
        if (!style.is_object()) return 0.0;
        const auto found = style.find(key);
        if (found == style.end() || !found->is_number()) return 0.0;
        return found->is_number_integer() ? static_cast<double>(found->get<std::int64_t>()) : found->get<double>();
    };
    const bool has_pad = style.is_object() && style.contains("padding_em") && style["padding_em"].is_number();
    const bool has_align = style.is_object() && style.contains("align") && style["align"].is_string();
    const double fit_pad = has_pad ? std::clamp(number("padding_em"), 0.05, 1.5) : kFitPad;
    const std::string align = has_align ? style["align"].get<std::string>() : std::string("top");

    std::array<double, 2> box{0.0, 0.0};
    if (core::is_symbol(balloon)) {
        const double points = number("points");
        const double depth = number("spike_depth");
        const auto [text_w, text_h] = block_size(breaks, em);
        box = symbol_box(balloon, text_w, text_h, em, points >= 4 && points <= 12 ? static_cast<int>(points) : 0,
                         depth > 0 ? 1 - core::py_max(0.05, core::py_min(0.6, depth)) : 0.0, fit_pad);
    } else if (!has_pad && !has_align) {
        const double sides = number("sides");
        box = measure(breaks, balloon, em, sides >= 5 && sides <= 12 ? static_cast<int>(sides) : 0);
    } else {
        std::vector<std::string> cols;
        for (const std::string& b : breaks) {
            if (!b.empty()) cols.push_back(b);
        }
        if (cols.empty()) cols.push_back(" ");
        std::size_t longest = 0;
        for (const std::string& col : cols) longest = std::max(longest, text::length(col));
        const double count = static_cast<double>(cols.size());
        if (balloon == "sfx") {
            box = {kSfxEmMm * count, kSfxEmMm * static_cast<double>(longest)};
        } else {
            const double text_w = em * count + em * kLeading * (count - 1);
            const double text_h = em * static_cast<double>(longest);
            if (ellipse_kind(balloon) || spiked(balloon)) {
                std::vector<std::array<double, 4>> rects;
                rects.reserve(cols.size());
                for (std::size_t i = 0; i < cols.size(); ++i) {
                    const double x1 = text_w - static_cast<double>(i) * em * (1 + kLeading);
                    const double col_h = em * static_cast<double>(std::max<std::size_t>(1, text::length(cols[i])));
                    const double y0 = align == "center" ? (text_h - col_h) * 0.5 : align == "bottom" ? (text_h - col_h) : 0.0;
                    rects.push_back({x1 - em, y0, x1, y0 + col_h});
                }
                const auto legacy_oval = ellipse_around(block_points(rects, em * kFitPad), hug_power(balloon));
                const double keep = hug_keep(balloon, spiked(balloon));
                box = {legacy_oval[0] / keep, legacy_oval[1] / keep};
                if (spiked(balloon)) {
                    const auto shout_oval = ellipse_around(block_points(rects, em * fit_pad), 2.0);
                    box = {shout_oval[0] / keep, shout_oval[1] / keep};
                } else if (fit_pad > kFitPad + 1e-6) {
                    const double min_ratio = (balloon == "whisper") ? 0.46 : 0.40;
                    std::array<double, 4> best_oval{0.0, 0.0, 0.0, 0.0};
                    const auto pts = block_points(rects, em * fit_pad);
                    double min_x = pts[0][0], max_x = pts[0][0], min_y = pts[0][1], max_y = pts[0][1];
                    for (const auto& pt : pts) {
                        min_x = std::min(min_x, pt[0]), max_x = std::max(max_x, pt[0]);
                        min_y = std::min(min_y, pt[1]), max_y = std::max(max_y, pt[1]);
                    }
                    const double sx = (max_x - min_x) != 0 ? (max_x - min_x) : 1.0;
                    const double sy = (max_y - min_y) != 0 ? (max_y - min_y) : 1.0;
                    bool have_o = false;
                    double best_a = 0.0;
                    std::array<double, 2> ctr{0.0, 0.0}, best_c{0.0, 0.0};
                    for (const double stp : {0.18, 0.05}) {
                        const auto xs = linspace9(sx * stp);
                        const auto ys = linspace9(sy * stp);
                        std::vector<std::array<double, 2>> offs;
                        for (int r = 0; r < 9; ++r) {
                            for (int c = 0; c < 9; ++c) offs.push_back({ctr[0] + xs[c], ctr[1] + ys[r]});
                        }
                        for (const double ratio : kRatios) {
                            if (ratio < min_ratio - 1e-9) continue;
                            std::size_t k = 0;
                            double least = 0.0;
                            for (std::size_t o = 0; o < offs.size(); ++o) {
                                double need = -std::numeric_limits<double>::infinity();
                                for (const auto& pt : pts) {
                                    const double d = power((pt[0] - offs[o][0]) / ratio, 2.0) + power(pt[1] - offs[o][1], 2.0);
                                    need = std::max(need, d);
                                }
                                if (o == 0 || need < least) {
                                    least = need;
                                    k = o;
                                }
                            }
                            const double b = std::sqrt(std::max(0.0, least));
                            const double area = ratio * b * b;
                            if (!have_o || area < best_a) {
                                have_o = true;
                                best_a = area;
                                best_oval = {2.0 * ratio * b, 2.0 * b, offs[k][0], offs[k][1]};
                                best_c = offs[k];
                            }
                        }
                        ctr = best_c;
                    }
                    if (have_o) box = {best_oval[0] * 1.015, best_oval[1] * 1.015};
                }
            } else if (balloon == "capsule") {
                const double fit = em * fit_pad;
                const double narrow = core::py_min(text_w, text_h);
                const double longer = core::py_max(text_w, text_h);
                const double radius = narrow / 2 + fit + em * 0.3;
                const double corner = narrow / 2 + fit;
                const double into = std::sqrt(std::max(0.0, radius * radius - corner * corner));
                const double length = core::py_max(2 * radius, longer + 2 * fit + 2 * (radius - into));
                box = text_w <= text_h ? std::array<double, 2>{2 * radius, length} : std::array<double, 2>{length, 2 * radius};
            } else if (balloon == "polygon") {
                const double sides = number("sides");
                const double fit = em * fit_pad;
                const double grow = polygon_room(sides >= 5 && sides <= 12 ? static_cast<int>(sides) : 0);
                box = {(text_w + 2 * fit) * grow, (text_h + 2 * fit) * grow};
            } else {
                double pad = in(balloon, {"none", "aside"}) ? 0.0 : std::max(em / 4, em * fit_pad);
                if (in(balloon, {"dotted_box", "tone_box", "fancy_box"})) pad = std::max(em * 0.75, em * fit_pad * 1.35);
                if (balloon == "electric") {
                    box = {(text_w + 2 * pad) / 0.76, (text_h + 2 * pad) / 0.76};
                } else {
                    box = {text_w + 2 * pad, text_h + 2 * pad};
                }
            }
        }
    }
    // (the drips run below the body: the box that much taller — core::drip_reach takes them off again, up to 0.6 of the
    // box's height)
    const double drip = number("drip_mm");
    if (drip > 0 && !in(balloon, {"dotted_box", "flash", "picture", "sfx", "none", "aside"})) box[1] += core::py_min(drip, 30.0);
    return box;
}

double polygon_room(int sides) {
    // (the polygon of a square box, its corners sharp: how far past its sides the corners of a block as big as the box
    // lie — the same for a box of any shape, the polygon being stretched with it. A polygon of an odd number of sides
    // is not the same above and below: the block sits where it needs the least room, as the renderer's fit moves the
    // letters, and 2% is left for the steps that fit moves them by. The polygon's corners come from render/libm_float,
    // the same bits everywhere)
    const double half = 1000.0;
    const int n = sides == 0 ? 8 : std::clamp(sides, 5, 12);
    std::vector<std::array<double, 2>> outline;
    for (const render::text::clean::P& p : render::text::clean::polygon(render::text::clean::Box{-half, -half, half, half}, n, 0.0)) {
        outline.push_back({p.x, p.y});
    }
    const auto room_at = [&](double dy) {
        double worst = 1.0;
        for (const double x : {-half, half}) {
            for (const double y : {-half, half}) worst = core::py_max(worst, render::text::shape_gauge("polygon", x, y + dy, half, half, &outline));
        }
        return worst;
    };
    if (n % 2 == 0) return room_at(0.0);
    double best = room_at(0.0);
    for (int step = -16; step <= 16; ++step) best = core::py_min(best, room_at(half * static_cast<double>(step) / 40.0));  // (up or down, 0.4 of the block at most)
    return best * 1.02;
}

std::string fits(const Box& rect, const std::string& balloon, std::size_t others, double em) {
    const double w = rect[2];
    const double h = rect[3];
    const double room_w = w - 2 * kMarginMm;
    const double room_h = h - 2 * kMarginMm;
    double chars = 0;
    double cols = 0;
    if (balloon == "sfx") {
        chars = py_floordiv(room_h, kSfxEmMm);
        cols = py_floordiv(room_w, kSfxEmMm);
    } else if (balloon == "capsule") {
        // (fukidashi@1, as measure sizes it: one column's round ends take 0.81 em of its height, the round sides 0.9 em
        // of its width)
        const double fit = em * kFitPad;
        const double radius = em / 2 + fit + em * 0.3;
        const double corner = em / 2 + fit;
        const double ends = 2 * fit + 2 * (radius - std::sqrt(radius * radius - corner * corner));
        chars = py_floordiv(room_h - ends, em);
        cols = py_floordiv((room_w - 2 * fit - em * 0.6) + em * kLeading, em * (1 + kLeading));
    } else if (balloon == "polygon" || core::is_symbol(balloon)) {
        // (as measure sizes it: the words' block with the fit's pad, polygon_room — a symbol: symbol_room — times as big)
        const double fit = em * kFitPad;
        const double grow_by = balloon == "polygon" ? polygon_room(0) : symbol_room(balloon);
        chars = py_floordiv(room_h / grow_by - 2 * fit, em);
        cols = py_floordiv((room_w / grow_by - 2 * fit) + em * kLeading, em * (1 + kLeading));
    } else {
        const double grow_by = (ellipse_kind(balloon) || spiked(balloon)) ? std::pow(2.0, 0.5) / (1 - spiked(balloon).value_or(0.0)) : 1.0;
        const double pad = balloon == "none" ? 0.0 : em / 4;
        chars = py_floordiv((room_h - 2 * pad) / grow_by, em);
        cols = py_floordiv(((room_w - 2 * pad) / grow_by) + em * kLeading, em * (1 + kLeading));
    }
    // (int(…) of the quotient, then max(0, …))
    const auto count = [](double v) { return std::to_string(std::max<long long>(0, core::py_trunc_int(v))); };
    const std::string where = "このコマ（" + fixed(w, 0) + "×" + fixed(h, 0) + " mm）のこの形のフキダシには、1 列 " + count(chars) + " 字・" +
                              count(cols) + " 列まで";
    return where + (others ? "（ほかの台詞と場所を分け合うので、実際はもっと少ない）" : "");
}

double gap(const Box& a, const Box& b) {
    const auto [ax, ay, aw, ah] = a;
    const auto [bx, by, bw, bh] = b;
    const double dx = core::py_max(0.0, core::py_max(bx - (ax + aw), ax - (bx + bw)));
    const double dy = core::py_max(0.0, core::py_max(by - (ay + ah), ay - (by + bh)));
    return std::pow(dx * dx + dy * dy, 0.5);
}

double overlap(const Box& a, const Box& b) {
    const auto [ax, ay, aw, ah] = a;
    const auto [bx, by, bw, bh] = b;
    const double dx = core::py_min(ax + aw, bx + bw) - core::py_max(ax, bx);
    const double dy = core::py_min(ay + ah, by + bh) - core::py_max(ay, by);
    return dx > 0 && dy > 0 ? dx * dy : 0.0;
}

bool Room::allows(const Box& box) const {
    if (std::any_of(neighbours.begin(), neighbours.end(), [&box](const Box& n) { return overlap(box, n) > 0; })) return false;
    if (taken == nullptr) return true;
    return !touches_any(box, *taken, taken_count);
}

std::optional<std::pair<Box, bool>> find_spot(const Box& rect, std::array<double, 2> size, const std::vector<Box>& placed,
                                              const std::vector<Figure>& figs, const Json& speaker_id,
                                              const std::optional<std::array<double, 2>>& near, const Room* room) {
    const auto [x0, y0, w, h] = rect;
    const auto [bw, bh] = size;
    const double edge_pad = near ? 1.0 : kMarginMm;
    double left = x0 + edge_pad;
    double top = y0 + edge_pad;
    double right = x0 + w - edge_pad;
    double bottom = y0 + h - edge_pad;
    const double inner_right = x0 + w - kMarginMm;
    const double inner_top = y0 + kMarginMm;
    if (room != nullptr) {
        const double over_cap = room->max_over_mm;
        const double share_cap = over_cap > kOverMm ? 0.42 : 0.3;
        const double ox = core::py_min(over_cap, bw * share_cap);
        const double oy = core::py_min(over_cap, bh * share_cap);
        left = x0 - ox;
        top = y0 - oy;
        right = x0 + w + ox;
        bottom = y0 + h + oy;
        if (room->page) {  // (at most a little past the panels' outer edge, into the page's margin)
            const auto [px0, py0, px1, py1] = *room->page;
            left = core::py_max(left, px0 - 4.0);
            top = core::py_max(top, py0 - 4.0);
            right = core::py_min(right, px1 + 4.0);
            bottom = core::py_min(bottom, py1 + 4.0);
        }
    }
    if (bw > right - left || bh > bottom - top) return std::nullopt;
    const std::optional<Box> prev = placed.empty() ? std::nullopt : std::optional<Box>(placed.back());
    const Figure* speaker = nullptr;
    if (core::py_truthy(speaker_id)) {
        for (const Figure& f : figs) {
            if (core::py_equals(f.char_id, speaker_id)) {
                speaker = &f;
                break;
            }
        }
    }
    bool have = false;
    double best_cost = 0;
    Box best_box{};
    bool best_face = false;
    for (double y = top; y + bh <= bottom + 1e-6; y += kStepMm) {
        for (double x = right - bw; x >= left - 1e-6; x -= kStepMm) {
            const Box box{x, y, bw, bh};
            if (near) {
                if (touches_any(box, placed)) continue;
                if (room != nullptr && (!room->allows(box) || !centre_in(box, rect))) continue;
                std::vector<double> faces;
                std::vector<double> bodies;
                for (const Figure& f : figs) {
                    faces.push_back(overlap(box, head_of(f)));
                    bodies.push_back(overlap(box, body_of(f)));
                }
                const double face = core::py_float_sum(faces);
                const double body = core::py_float_sum(bodies);
                const double cx = x + bw / 2;
                const double cy = y + bh / 2;
                const double cost = 20000.0 * face / (bw * bh) + 8.0 * body / (bw * bh) +
                                    std::pow(std::pow(cx - (*near)[0], 2) + std::pow(cy - (*near)[1], 2), 0.5);
                if (!have || cost < best_cost) {
                    have = true;
                    best_cost = cost;
                    best_box = box;
                    best_face = face > 0;
                }
            } else if (!touches_any(box, placed) && after(box, prev) && (room == nullptr || room->allows(box)) && centre_in(box, rect)) {
                std::vector<double> faces;
                std::vector<double> bodies;
                for (const Figure& f : figs) {
                    faces.push_back(overlap(box, head_of(f)));
                    bodies.push_back(overlap(box, body_of(f)));
                }
                const double face = core::py_float_sum(faces);
                const double body = core::py_float_sum(bodies);
                const double over_weight = (room != nullptr && room->max_over_mm > kOverMm) ? 0.15 : 0.6;
                double cost = 20000.0 * face / (bw * bh) + 3.0 * body / (bw * bh) + over_weight * over(box, rect);
                if (speaker != nullptr) {
                    const double to_speaker = gap(box, head_of(*speaker));
                    const double cx = x + bw / 2;
                    const Box head = head_of(*speaker);
                    const double hx = head[0] + head[2] / 2;
                    cost += 2.0 * to_speaker + 0.25 * std::abs(cx - hx) +
                            0.3 * core::py_max(0.0, y + bh / 2 - (head[1] + head[3]));
                    cost += 8.0 * core::py_max(0.0, kTailRoomMm - to_speaker);  // (room for the tail between balloon and face)
                    for (const Figure& f : figs) {
                        if (&f == speaker) continue;
                        if (gap(box, head_of(f)) + 1.0 < to_speaker) {
                            cost += 60.0;  // (nearer someone else: it would read as their line)
                            break;
                        }
                    }
                } else {
                    cost += std::abs(inner_right - (x + bw)) + 1.2 * std::abs(y - inner_top);
                }
                if (!have || cost < best_cost) {
                    have = true;
                    best_cost = cost;
                    best_box = box;
                    best_face = face > 0;
                }
            }
        }
    }
    if (!have) return std::nullopt;
    return std::pair<Box, bool>{best_box, best_face};
}

std::optional<std::array<double, 2>> tail_to(const Box& box, const Box& head, const std::string& balloon) {
    const auto [x, y, w, h] = box;
    const double sx = x + w / 2;
    const double sy = y + h / 2;
    const auto [hx, hy, hw, hh] = head;
    const double mx = hx + hw / 2;
    const double my = hy + hh * 0.72;
    const double stop = balloon == "thought" ? 2.5 : 1.2;
    const Box grown{hx - stop, hy - stop, hw + 2 * stop, hh + 2 * stop};
    const double dx = mx - sx;
    const double dy = my - sy;
    const double dist = std::pow(dx * dx + dy * dy, 0.5);
    if (dist < 1e-6) return std::nullopt;
    const double ux = dx / dist;
    const double uy = dy / dist;
    // Measure from the balloon's actual drawn contour: true L2 ellipse (p = 2.0) for ovals, superellipse (3.2) for capsule/rounded.
    const double p = (balloon == "capsule" || balloon == "rounded") ? 3.2 : 2.0;
    const double keep = balloon == "shout" ? hug_keep(balloon, spiked(balloon)) : 1.0;
    const double a = core::py_max(1.0, (w / 2) * keep);
    const double b = core::py_max(1.0, (h / 2) * keep);
    const double edge =
        1.0 / core::py_max(1e-6, std::pow(std::pow(std::abs(ux) / a, p) + std::pow(std::abs(uy) / b, p), 1.0 / p));

    double enter = 1.0;
    for (int i = 0; i <= 200; ++i) {
        const double t = static_cast<double>(i) / 200;
        const double px = sx + dx * t;
        const double py = sy + dy * t;
        if (grown[0] <= px && px <= grown[0] + grown[2] && grown[1] <= py && py <= grown[1] + grown[3]) {
            enter = t;
            break;
        }
    }
    double tx = sx + dx * enter;
    double ty = sy + dy * enter;
    double face = dist;
    for (int i = 0; i <= 400; ++i) {
        const double t = static_cast<double>(i) / 400;
        const double px = sx + dx * t;
        const double py = sy + dy * t;
        if (hx <= px && px <= hx + hw && hy <= py && py <= hy + hh) {
            face = t * dist;
            break;
        }
    }
    if (x <= tx && tx <= x + w && y <= ty && ty <= y + h) {  // (the head is right against the balloon: a short point, never entering head)
        const double reach = core::py_max(edge + 0.4, core::py_min(edge + 3.2, face - 0.6));
        return std::array<double, 2>{sx + ux * reach, sy + uy * reach};
    }
    double reach = std::pow(std::pow(tx - sx, 2) + std::pow(ty - sy, 2), 0.5);
    // Avoid invisible < 3.4 mm nubs whenever there is clear room before the speaker's head.
    if (reach < edge + 3.4 && face > edge + 4.2) {
        reach = std::min(face - 0.8, edge + 3.8);
        tx = sx + ux * reach;
        ty = sy + uy * reach;
    }
    // Modern Japanese manga short pointer: when the balloon sits right beside its speaker (`reach - edge <= 8.0 mm`),
    // point cleanly just short of the face; when the speaker is farther away (`> 8.0 mm`), clamp protrusion to a crisp
    // 3.8..5.6 mm pointer (5.5..8.5 mm for thought bubble trails) so tails never stretch like long needles across panels.
    const double close_limit = balloon == "thought" ? 11.0 : 8.0;
    if (reach - edge > close_limit) {
        const double past = balloon == "thought" ? std::clamp(core::py_min(w, h) * 0.28, 5.5, 8.5)
                                                 : std::clamp(core::py_min(w, h) * 0.19, 3.8, 5.6);
        const double longest = edge + past;
        if (reach > longest) {
            tx = sx + ux * longest;
            ty = sy + uy * longest;
        }
    }
    return std::array<double, 2>{tx, ty};
}

std::pair<std::vector<BalloonPlacement>, std::vector<studio::Issue>> place_page(const Json& plan, const layout::CompiledLayout& compiled,
                                                                                 const Json& bible, const Json& speakers) {
    const Json kinds = looks(bible);
    std::optional<std::string> title_slot;
    if (core::truthy_at(plan, "title")) {  // (扉: the title and the author's name, set before the lines in their panel)
        const Json shape = core::truthy_at(plan, "tiers") ? Json::object() : template_shape(core::py_get(plan, "template"));
        const Json given = core::py_get(shape, "title");
        if (core::py_truthy(given)) {
            title_slot = core::py_str(given);
        } else if (!compiled.reading_order.empty()) {
            title_slot = compiled.reading_order[0];
        }
    }
    std::vector<BalloonPlacement> placements;
    std::vector<studio::Issue> issues;
    std::optional<std::array<double, 4>> page;
    if (!compiled.leaf_rects_mm.empty()) {
        std::array<double, 4> edge{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(),
                                   -std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
        for (const auto& [slot, r] : compiled.leaf_rects_mm) {
            const Box b = as_box(r);
            edge[0] = std::min(edge[0], b[0]);
            edge[1] = std::min(edge[1], b[1]);
            edge[2] = std::max(edge[2], b[0] + b[2]);
            edge[3] = std::max(edge[3], b[1] + b[3]);
        }
        page = edge;
    }
    std::vector<Box> on_page;  // (every balloon so far, so one running over its border never meets the next panel's)
    const std::vector<Json> panels = core::iterate(core::py_get(plan, "panels", Json::array()));
    for (std::size_t pi = 0; pi < panels.size(); ++pi) {
        const Json& panel = panels[pi];
        const std::string slot = core::py_str(core::py_get(panel, "slot"));
        const layout::RectMm* rect_mm = core::py_get(panel, "slot").is_string() ? compiled.rect_of(slot) : nullptr;
        if (rect_mm == nullptr) continue;
        const Box rect = as_box(*rect_mm);
        const std::vector<Figure> figs = figures(panel, *rect_mm);
        std::vector<Box> placed;
        Room room;
        room.page = page;
        const bool border_overlap =
            core::truthy_at(panel, "allow_border_overlap") || core::truthy_at(plan, "allow_border_overlap") ||
            core::truthy_at(core::py_or(core::py_get(core::py_or(bible, Json::object()), "style"), Json::object()), "allow_border_overlap");
        if (border_overlap) room.max_over_mm = 14.0;
        for (const auto& [other, r] : compiled.leaf_rects_mm) {
            if (other != slot) room.neighbours.push_back(grow(as_box(r), -2.0));
        }
        room.taken = &on_page;
        if (title_slot && slot == *title_slot) {
            for (BalloonPlacement& item : title_placements(slot, rect, bible, kinds.contains("title") ? kinds["title"] : Json::object())) {
                placed.push_back({item.x_mm, item.y_mm, item.w_mm, item.h_mm});
                placements.push_back(std::move(item));
            }
        }
        const std::vector<Json> lines = core::iterate(core::py_get(panel, "lines", Json::array()));
        for (std::size_t li = 0; li < lines.size(); ++li) {
            const Json& line = lines[li];
            const std::string path = "/panels/" + std::to_string(pi) + "/lines/" + std::to_string(li);
            const Json said = core::py_get(line, "balloon");  // (none: a spoken line, its shape by its words)
            const std::string balloon = said.is_null() ? std::string("speech") : core::py_str(said);
            Json style = look_style(kinds.contains(balloon) ? kinds[balloon] : Json::object(), balloon);
            if (balloon == "aside") style["rotate_deg"] = li % 2 == 0 ? kAsideTilt : -kAsideTilt;  // (呟き: leaning one way then the other)
            double sfx_scale = 1.0;
            if (const Json line_scale = core::py_get(line, "scale"); !line_scale.is_null() && line_scale.is_number()) {
                const double sc = std::clamp(core::to_float(line_scale), 0.4, 2.5);
                if (balloon == "sfx") {
                    sfx_scale = sc;
                    style["size_mm"] = core::py_round(kSfxEmMm * sc, 2);
                } else {
                    const double base_em = core::to_float(core::py_or(core::py_get(style, "size_mm"), Json(kEmMm)));
                    style["size_mm"] = core::py_round(base_em * sc, 2);
                }
            } else if (balloon == "sfx") {
                const Json sfx_look = kinds.contains("sfx") ? kinds["sfx"] : Json::object();
                if (const Json look_sc = core::py_get(sfx_look, "scale"); !look_sc.is_null() && look_sc.is_number()) {
                    sfx_scale = std::clamp(core::to_float(look_sc), 0.4, 2.5);
                    if (std::abs(sfx_scale - 1.0) > 1e-3) style["size_mm"] = core::py_round(kSfxEmMm * sfx_scale, 2);
                }
            }
            if (const Json rot = core::py_get(line, "rotate_deg"); !rot.is_null() && rot.is_number()) {
                style["rotate_deg"] = core::py_round(std::clamp(core::to_float(rot), -60.0, 60.0), 2);
            }
            if (const Json arc_v = core::py_get(line, "arc"); !arc_v.is_null() && arc_v.is_number()) {
                style["arc"] = core::py_round(std::clamp(core::to_float(arc_v), -1.0, 1.0), 3);
            }
            if (const Json out_mm = core::py_get(line, "outline_mm"); !out_mm.is_null() && out_mm.is_number()) {
                const double omm = std::clamp(core::to_float(out_mm), 0.0, 3.0);
                style["outline_mm"] = core::py_round(omm, 2);
                if (omm > 0.0 && !style.contains("outline_rgb")) style["outline_rgb"] = Json::array({255, 255, 255});
            }
            // P1: Forward unlocked fukidashi@1 / fukidashi@2 / pinned properties directly from name_plan lines[].
            if (core::truthy_at(line, "tcy")) style["tcy"] = true;
            if (core::truthy_at(line, "double")) style["double"] = true;
            if (core::truthy_at(line, "pinned")) style["pinned"] = true;
            if (const Json wmm = core::py_get(line, "wave_mm"); !wmm.is_null() && wmm.is_number()) {
                style["wave_mm"] = core::py_round(std::clamp(core::to_float(wmm), 0.0, 3.0), 2);
            }
            if (const Json dmm = core::py_get(line, "drip_mm"); !dmm.is_null() && dmm.is_number()) {
                const double dv = std::clamp(core::to_float(dmm), 0.0, 30.0);
                if (dv > 0.0) style["drip_mm"] = core::py_round(dv, 2);
            }
            if (const Json bmm = core::py_get(line, "border_mm"); !bmm.is_null() && bmm.is_number()) {
                style["border_mm"] = core::py_round(std::max(0.0, core::to_float(bmm)), 3);
            }
            if (const Json ft = core::py_get(line, "fill_tone"); ft.is_object()) {
                Json clean_ft = Json::object();
                for (const auto& [fk, fv] : ft.items()) {
                    if (!fv.is_null()) clean_ft[fk] = fv;
                }
                if (!clean_ft.empty()) style["fill_tone"] = std::move(clean_ft);
            }
            if (const Json pem = core::py_get(line, "padding_em"); !pem.is_null() && pem.is_number()) {
                style["padding_em"] = core::py_round(std::clamp(core::to_float(pem), 0.05, 1.5), 3);
            }
            if (const Json al = core::py_get(line, "align"); al.is_string() && !al.get<std::string>().empty()) {
                style["align"] = al;
            }
            if (const Json ash = core::py_get(line, "auto_shrink"); ash.is_boolean()) {
                style["auto_shrink"] = ash.get<bool>();
            }
            if (const Json ds = core::py_get(line, "dash_style"); ds.is_string() && !ds.get<std::string>().empty()) {
                style["dash_style"] = ds;
            }
            if (const Json tw = core::py_get(line, "tail_width_mm"); !tw.is_null() && tw.is_number()) {
                style["tail_width_mm"] = core::py_round(std::clamp(core::to_float(tw), 0.8, 15.0), 2);
            }
            const Json look_cfg = kinds.contains(balloon) ? kinds[balloon] : Json::object();
            const bool want_diamond =
                core::truthy_at(line, "diamond_breaks") ||
                (core::py_get(line, "diamond_breaks").is_null() && core::truthy_at(look_cfg, "diamond_breaks"));
            const bool want_auto_tcy =
                core::truthy_at(line, "auto_tcy") ||
                (core::py_get(line, "auto_tcy").is_null() && core::truthy_at(look_cfg, "auto_tcy"));

            const double em = core::to_float(core::py_or(core::py_get(style, "size_mm"), Json(kEmMm)));
            std::vector<std::string> breaks = strings_of(core::py_get(line, "breaks", Json::array()));
            if (want_diamond && !breaks.empty()) {
                const std::size_t hint_cols = breaks.size() >= 2 ? breaks.size() : 0;
                breaks = diamond_breaks(joined(breaks, ""), hint_cols);
            }
            const std::string full_text = joined(breaks, "\n");
            Json line_style_runs = core::py_get(line, "style_runs");
            if (want_auto_tcy) line_style_runs = auto_tcy_runs(full_text, line_style_runs);

            // (fukidashi@1: a line that says no kind, one tall column, is said in a capsule; a kind that is said is kept)
            const std::string drawn = shape_for(breaks, said, em);
            if (!style.contains("align") && breaks.size() >= 2 && in(drawn, {"speech", "thought", "whisper"})) {
                style["align"] = "center";
            }
            // Default commercial airy inner padding on oval balloons (speech, thought, whisper) whose legacy power-2.6
            // fit left only 0.15 em at 45-degree corners; other shapes (capsule, polygon, rounded...) keep legacy measure
            // unless padding_em is explicitly requested.
            const bool wants_airy_balloon = in(drawn, {"speech", "thought", "whisper"});
            const bool explicit_pad = style.contains("padding_em");
            const double target_pad = explicit_pad ? core::to_float(style["padding_em"]) : (wants_airy_balloon ? core::kCommercialPadEm : kFitPad);

            const auto measure_with_pad = [&](double pad_val) {
                Json trial = style;
                if (wants_airy_balloon || explicit_pad) trial["padding_em"] = pad_val;
                std::array<double, 2> s = (trial.contains("drip_mm") || core::is_symbol(drawn) || trial.contains("padding_em") || trial.contains("align"))
                                              ? measure_styled(breaks, drawn, em, trial)
                                              : measure(breaks, drawn, em);
                if (drawn == "sfx" && std::abs(sfx_scale - 1.0) > 1e-3) {
                    s[0] *= sfx_scale;
                    s[1] *= sfx_scale;
                }
                return s;
            };
            std::array<double, 2> size = measure_with_pad(target_pad);
            const Json beat_id = core::py_get(line, "beat_id");
            const Json speaker_id = speakers.is_object() && beat_id.is_string() && speakers.contains(beat_id.get<std::string>())
                                        ? speakers[beat_id.get<std::string>()]
                                        : Json();
            std::optional<std::array<double, 2>> near;
            const Json where = core::py_get(panel, "sfx_at");
            if (balloon == "sfx" && where.is_array() && where.size() == 2) {  // (the sound's source, 0..1)
                near = std::array<double, 2>{rect[0] + rect[2] * core::py_min(1.0, core::py_max(0.0, core::to_float(where[0]))),
                                             rect[1] + rect[3] * core::py_min(1.0, core::py_max(0.0, core::to_float(where[1])))};
            }
            const bool prev_here = !placements.empty() && placements.back().slot == slot;
            std::optional<std::string> group;
            if (const Json explicit_grp = core::py_get(line, "group"); explicit_grp.is_string() && !explicit_grp.get<std::string>().empty()) {
                group = explicit_grp.get<std::string>();
            }
            double chosen_pad = target_pad;
            auto try_place = [&](const std::array<double, 2>& cand_size, bool commit_prev_group) -> std::optional<std::pair<Box, bool>> {
                std::optional<std::pair<Box, bool>> found;
                if (prev_here) {
                    const BalloonPlacement& prev = placements.back();
                    const Json prev_group = prev.style ? core::py_get(*prev.style, "group") : Json();
                    const bool explicit_same_group = group && core::py_truthy(prev_group) && core::py_str(prev_group) == *group;
                    const bool same = explicit_same_group ||
                                      (!group && core::py_truthy(speaker_id) && core::py_equals(Json(prev.speaker_id), speaker_id) &&
                                       std::any_of(std::begin(kJoined), std::end(kJoined), [&balloon](const char* k) { return balloon == k; }) &&
                                       prev.balloon == balloon);
                    if (same) {
                        found = joined_spot({prev.x_mm, prev.y_mm, prev.w_mm, prev.h_mm}, cand_size, rect, placed,
                                            placed.empty() ? 0 : placed.size() - 1, figs, room);
                        if (found && commit_prev_group) {
                            if (!group) {
                                group = core::py_truthy(prev_group) ? core::py_str(prev_group)
                                                                    : "said" + std::to_string(pi) + "." + std::to_string(prev.line_index);
                            }
                            Json restyled = prev.style ? *prev.style : Json::object();
                            restyled["group"] = *group;
                            placements.back().style = restyled;
                        }
                    }
                }
                if (!found) found = find_spot(rect, cand_size, placed, figs, speaker_id, near, &room);
                return found;
            };

            std::optional<std::pair<Box, bool>> spot = try_place(size, false);
            if (wants_airy_balloon && target_pad > kFitPad + 1e-6 && (!spot || (!explicit_pad && spot->second))) {
                for (const double fallback_pad : {0.28, kFitPad}) {
                    if (fallback_pad >= target_pad - 1e-6) continue;
                    const auto fb_size = measure_with_pad(fallback_pad);
                    const auto fb_spot = try_place(fb_size, false);
                    if (fb_spot && (!spot || (spot->second && !fb_spot->second))) {
                        size = fb_size;
                        spot = fb_spot;
                        chosen_pad = fallback_pad;
                        if (!fb_spot->second) break;
                    }
                }
            }
            if (spot) {
                spot = try_place(size, true);  // finalize joined group link if applicable
                if (wants_airy_balloon && chosen_pad > kFitPad + 1e-6) {
                    style["padding_em"] = core::py_round(chosen_pad, 3);
                    if (!style.contains("tail_width_mm")) style["tail_width_mm"] = (drawn == "whisper") ? 3.0 : 3.5;
                } else if (!explicit_pad) {
                    style.erase("padding_em");
                }
            }
            if (!spot) {
                issues.push_back(error("balloon_overflow", path, "コマ " + slot + " に台詞が入らない（" + fixed(size[0], 0) + "×" + fixed(size[1], 0) + " mm）",
                                       fits(rect, drawn, placed.size(), em) + "。台詞を短くする、breaks で列を分ける、" +
                                           "台詞を別のコマに移す、コマを大きくする"));
                continue;
            }
            const auto [box, covers_face] = *spot;
            if (covers_face && balloon != "sfx" && balloon != "none") {  // (a sound or bare text over a face is the drawing's)
                issues.push_back(warning("balloon_covers_face", path, "コマ " + slot + " で台詞が顔にかかる", "台詞を減らすか、人物の pos を変える"));
            }
            placed.push_back(box);
            on_page.push_back(box);
            if (group) style["group"] = *group;
            BalloonPlacement item;
            item.slot = slot;
            item.line_index = static_cast<std::int64_t>(li);
            item.beat_id = core::py_get(line, "beat_id", Json(""));
            item.text = full_text;
            item.balloon = balloon == "aside" ? "none" : drawn;
            item.x_mm = core::py_round(box[0], 2);
            item.y_mm = core::py_round(box[1], 2);
            item.w_mm = core::py_round(box[2], 2);
            item.h_mm = core::py_round(box[3], 2);
            const Json explicit_tail_to = core::py_get(line, "tail_to");
            const Json explicit_tail_kind = core::py_get(line, "tail_kind");
            const bool force_no_tail = explicit_tail_kind.is_string() && explicit_tail_kind.get<std::string>() == "none";
            const bool is_second_in_group =
                group && prev_here && placements.back().style && core::py_equals(core::py_get(*placements.back().style, "group"), Json(*group));
            if (force_no_tail) {
                // Explicitly suppress both outward and off-panel inward tails when tail_kind == "none".
            } else if (explicit_tail_to.is_array() && explicit_tail_to.size() == 2) {
                double tx = core::to_float(explicit_tail_to[0]);
                double ty = core::to_float(explicit_tail_to[1]);
                if (0.0 <= tx && tx <= 1.0 && 0.0 <= ty && ty <= 1.0) {
                    tx = rect[0] + rect[2] * tx;
                    ty = rect[1] + rect[3] * ty;
                }
                const std::array<double, 2> pt{core::py_round(tx, 2), core::py_round(ty, 2)};
                if (explicit_tail_kind.is_string() && !explicit_tail_kind.get<std::string>().empty()) {
                    item.tails = Json::array({Json::object({{"to", Json::array({pt[0], pt[1]})}, {"kind", explicit_tail_kind}})});
                } else {
                    item.tail = pt;
                }
            } else if (!is_second_in_group) {
                const bool is_airy = style.contains("padding_em") && core::to_float(style["padding_em"]) > kFitPad + 1e-6;
                const std::string line_kind = core::py_str(core::py_get(line, "balloon", Json("speech")));
                const auto auto_tip = tail_of(box, line_kind, speaker_id, figs, is_airy);
                if (auto_tip && explicit_tail_kind.is_string() && !explicit_tail_kind.get<std::string>().empty()) {
                    item.tails = Json::array(
                        {Json::object({{"to", Json::array({core::py_round((*auto_tip)[0], 2), core::py_round((*auto_tip)[1], 2)})},
                                       {"kind", explicit_tail_kind}})});
                } else if (auto_tip) {
                    item.tail = auto_tip;
                } else if (const auto inward = offpanel_inward_tail(box, rect, item.balloon, speaker_id, figs)) {
                    item.tails = *inward;
                }
            }
            if (const Json rr = core::py_get(line, "ruby_runs"); rr.is_array() && !rr.empty()) item.ruby_runs = rr;
            if (const Json er = core::py_get(line, "emphasis_runs"); er.is_array() && !er.empty()) item.emphasis_runs = er;
            if (line_style_runs.is_array() && !line_style_runs.empty()) item.style_runs = line_style_runs;
            item.speaker_id = core::py_truthy(speaker_id) ? core::py_str(speaker_id) : std::string();
            if (!style.empty()) item.style = style;
            placements.push_back(std::move(item));
        }
        const std::vector<Json> characters = core::iterate(core::py_or(core::py_get(panel, "characters", Json::array()), Json::array()));
        for (std::size_t ci = 0; ci < characters.size(); ++ci) {  // (名札: a small label by the character)
            const Json& character = characters[ci];
            const std::string tag = core::py_strip(core::py_str(core::py_or(core::py_get(character, "tag"), Json(""))));
            const Json id = core::py_get(character, "id");
            const auto fig = std::find_if(figs.begin(), figs.end(), [&id](const Figure& f) { return core::py_equals(f.char_id, id); });
            if (tag.empty() || fig == figs.end()) continue;
            const auto measured = measure({tag}, "rounded", kTagEmMm);  // (set across: the column's size turned)
            const Box head = head_of(*fig);
            const Box body = body_of(*fig);
            const std::array<double, 2> near{head[0] + head[2] / 2, body[1] + body[3] * 0.55};
            const auto spot = find_spot(rect, {measured[1], measured[0]}, placed, figs, Json(), near);
            if (!spot) {
                issues.push_back(warning("tag_overflow", "/panels/" + std::to_string(pi) + "/characters/" + std::to_string(ci) + "/tag",
                                         "コマ " + slot + " に名札が入らない", "名札を短くするか、コマを大きくする"));
                continue;
            }
            const Box box = spot->first;
            placed.push_back(box);
            on_page.push_back(box);
            BalloonPlacement item;
            item.slot = slot;
            item.line_index = -10 - static_cast<std::int64_t>(ci);
            item.text = tag;
            item.balloon = "rounded";
            item.x_mm = core::py_round(box[0], 2);
            item.y_mm = core::py_round(box[1], 2);
            item.w_mm = core::py_round(box[2], 2);
            item.h_mm = core::py_round(box[3], 2);
            item.style = Json::object({{"font", "gothic"}, {"size_mm", kTagEmMm}});
            item.wrap = "horizontal";
            placements.push_back(std::move(item));
        }
    }
    return {std::move(placements), std::move(issues)};
}

Json placements_to_ops(const Json& page_index, const std::vector<BalloonPlacement>& placements, const layout::CompiledLayout& compiled) {
    Json ops = Json::array();
    for (const BalloonPlacement& p : placements) {
        const std::string* frame_id = compiled.frame_of(p.slot);
        if (frame_id == nullptr) throw core::PyUncaught("KeyError", core::py_repr_str(p.slot));
        Json op = Json::object();
        op["op"] = "add_line";
        op["page"] = page_index;
        op["text"] = p.text;
        // The renderer prints the speaker name above the balloon (also in print), so leave it empty.
        op["speaker"] = "";
        op["frame_id"] = *frame_id;
        op["balloon"] = p.balloon;
        op["wrap"] = p.wrap;
        op["x_mm"] = p.x_mm;
        op["y_mm"] = p.y_mm;
        op["w_mm"] = p.w_mm;
        op["h_mm"] = p.h_mm;
        if (p.tails) {
            op["tails"] = *p.tails;
        } else if (p.tail) {
            op["tail"] = Json::array({core::py_round((*p.tail)[0], 2), core::py_round((*p.tail)[1], 2)});
        }
        if (p.ruby_runs) op["ruby_runs"] = *p.ruby_runs;
        if (p.emphasis_runs) op["emphasis_runs"] = *p.emphasis_runs;
        if (p.style_runs) op["style_runs"] = *p.style_runs;
        Json style = p.style ? *p.style : Json::object();
        if (!p.speaker_id.empty()) style["speaker_id"] = p.speaker_id;
        if (!style.empty()) op["style"] = style;
        ops.push_back(std::move(op));
    }
    return ops;
}

}  // namespace genko::service::letter
