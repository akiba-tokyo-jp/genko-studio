#include "core/fukidashi.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

#include "core/pyconv.hpp"
#include "core/pynum.hpp"
#include "core/pyops.hpp"
#include "core/smart.hpp"

namespace genko::core {

namespace {

template <typename Fn>
bool any_line(const Document& doc, Fn fn) {
    for (const StoryLine& line : doc.story) {
        if (fn(line)) return true;
    }
    for (const smart::WrittenPage& written : smart::written_pages(doc)) {
        for (const Layer& layer : written.page->layers) {
            if (layer.type && fn(*layer.type)) return true;
        }
    }
    return false;
}

// style.border_mm is there and 0 (a number: 0, 0.0 or false — what the drawing reads as no width).
bool border_zero(const StoryLine& line) {
    if (!line.style.is_object()) return false;
    const auto border = line.style.find("border_mm");
    if (border == line.style.end() || border->is_null()) return false;
    return (border->is_number() || border->is_boolean()) && !py_truthy(*border);
}

// [[x, y], …] moved by (dx, dy), to nine decimals; anything that is not such a list is left as it is.
void move_points(Json& points, double dx, double dy) {
    if (!points.is_array()) return;
    for (Json& p : points) {
        if (!p.is_array() || p.size() < 2 || !p[0].is_number() || !p[1].is_number()) continue;
        p[0] = py_round(p[0].get<double>() + dx, 9);
        p[1] = py_round(p[1].get<double>() + dy, 9);
    }
}

}  // namespace

bool is_oval(const StoryLine& line) {
    return line.balloon.empty() || line.balloon == "speech" || line.balloon == "thought" || line.balloon == "whisper";
}

bool letters_in_oval(const StoryLine& line) {
    if (!is_oval(line)) return false;
    if (line.native_type && line.native_type->is_object()) {  // (type@1: a point or box text is not set in a balloon)
        const auto shape = line.native_type->find("shape");
        if (shape != line.native_type->end() && shape->is_string() && (*shape == Json("box") || *shape == Json("point"))) return false;
    }
    if (!line.style.is_object()) return true;
    if (const auto hand = line.style.find("hand"); hand != line.style.end() && !py_truthy(*hand)) return false;
    if (const auto wobble = line.style.find("wobble"); wobble != line.style.end() && py_truthy(*wobble)) return false;
    return true;
}

bool legacy_oval(const StoryLine& line) { return letters_in_oval(line) && !(line.path && !line.path->empty()); }

bool is_symbol(std::string_view kind) { return kind == "heart" || kind == "star" || kind == "flower" || kind == "diamond"; }

namespace {

// A number of a line's style (0, 0.0 and what is not a number: none).
std::optional<double> style_number(const StoryLine& line, std::string_view key) {
    if (!line.style.is_object()) return std::nullopt;
    const auto found = line.style.find(key);
    if (found == line.style.end() || !found->is_number()) return std::nullopt;
    const double value = found->is_number_integer() ? static_cast<double>(found->get<std::int64_t>()) : found->get<double>();
    if (value == 0.0 || value != value) return std::nullopt;
    return value;
}

}  // namespace

int symbol_points(const StoryLine& line) {
    const std::optional<double> points = style_number(line, "points");
    if (!points) return line.balloon == "flower" ? 6 : 5;
    return static_cast<int>(py_max(4.0, py_min(12.0, *points)));
}

double star_inner(const StoryLine& line) {
    const double depth = style_number(line, "spike_depth").value_or(0.38);
    return 1 - py_max(0.05, py_min(0.6, depth));
}

double drip_reach(const StoryLine& line) {
    if (!line.style.is_object()) return 0.0;
    const auto drip = line.style.find("drip_mm");
    if (drip == line.style.end() || !drip->is_number()) return 0.0;
    if (line.path && !line.path->empty()) return 0.0;
    for (const std::string_view kind : {"dotted_box", "flash", "picture", "sfx", "none"}) {
        if (line.balloon == kind) return 0.0;
    }
    const double h = line.h_mm.value();
    const double asked = drip->is_number_integer() ? static_cast<double>(drip->get<std::int64_t>()) : drip->get<double>();
    if (!(asked > 0) || !(h > 0) || !(line.w_mm.value() > 0)) return 0.0;
    return py_round(py_min(py_min(asked, 30.0), 0.6 * h), 9);
}

std::array<double, 4> body_box(const StoryLine& line) {
    const double x = line.x_mm.value(), y = line.y_mm.value(), w = line.w_mm.value(), h = line.h_mm.value();
    const double drip = drip_reach(line);
    if (!(drip > 0)) return {x, y, w, h};
    return {x, y, w, py_round(h - drip, 9)};
}

std::array<double, 4> letter_box(const StoryLine& line) {
    const auto [x, y, w, h] = body_box(line);
    if (!legacy_oval(line) || !(w > 0) || !(h > 0)) return {x, y, w, h};
    const double letters_w = py_round(w / kOvalGrowth, 9);
    const double letters_h = py_round(h / kOvalGrowth, 9);
    return {py_round(x + (w - letters_w) / 2, 9), py_round(y + (h - letters_h) / 2, 9), letters_w, letters_h};
}

bool migrate_legacy_line(StoryLine& line) {
    bool changed = false;
    if (border_zero(line)) {
        line.style["border_mm"] = kHairlineMm;
        changed = true;
    }
    const double w = line.w_mm.value();
    const double h = line.h_mm.value();
    if (!legacy_oval(line) || !(w > 0) || !(h > 0)) return changed;
    const double x = line.x_mm.value();
    const double y = line.y_mm.value();
    const double grown_w = py_round(w * kOvalGrowth, 9);
    const double grown_h = py_round(h * kOvalGrowth, 9);
    const double grown_x = py_round(x - (grown_w - w) / 2, 9);
    const double grown_y = py_round(y - (grown_h - h) / 2, 9);
    line.x_mm = Num(grown_x);
    line.y_mm = Num(grown_y);
    line.w_mm = Num(grown_w);
    line.h_mm = Num(grown_h);
    // (what the line holds from its box's corner stays where it was on the page)
    if (line.style.is_object()) {
        if (const auto path = line.style.find("text_path"); path != line.style.end()) move_points(*path, x - grown_x, y - grown_y);
        if (const auto cuts = line.style.find("cuts"); cuts != line.style.end() && cuts->is_array()) {
            for (Json& cut : *cuts) {
                if (cut.is_object() && cut.contains("points")) move_points(cut["points"], x - grown_x, y - grown_y);
            }
        }
    }
    return true;
}

bool uses_fukidashi(const StoryLine& line) {
    if (line.balloon == "capsule" || line.balloon == "polygon") return true;
    if (line.style.is_object()) {
        for (const std::string_view key : {"corner_mm", "squircle", "sides", "wave_mm", "spike_alt", "dash_mm"}) {
            if (line.style.contains(key)) return true;
        }
    }
    for (const Json& tail : line.tails) {
        if (!tail.is_object()) continue;
        if (tail.contains("fillet_mm")) return true;
        if (const auto kind = tail.find("kind"); kind != tail.end() && *kind == Json("inward")) return true;
    }
    return false;
}

bool uses_fukidashi(const Document& doc) {
    return any_line(doc, [](const StoryLine& line) { return uses_fukidashi(line); });
}

bool uses_fukidashi2(const StoryLine& line) {
    if (is_symbol(line.balloon)) return true;
    if (line.style.is_object()) {
        for (const std::string_view key : {"pen_swell", "pen_angle", "pen_taper", "pen_strokes", "drip_mm", "drips", "drip_width_mm", "drip_seed", "points",
                                           "fill_tone", "fill_gradient"}) {
            if (line.style.contains(key)) return true;
        }
    }
    return false;
}

bool uses_fukidashi2(const Document& doc) {
    return any_line(doc, [](const StoryLine& line) { return uses_fukidashi2(line); });
}

bool says_balloon_geometry(const Document& doc) {
    return any_line(doc, [](const StoryLine& line) { return is_oval(line) || border_zero(line); });
}

namespace {

std::size_t utf8_codepoints(std::string_view s) {
    std::size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

// Effective cell length of a single line/column when vertical tcy runs compress multi-char tokens into 1 cell.
std::size_t effective_cells(std::string_view seg, const StoryLine& line, bool vertical) {
    std::size_t total = utf8_codepoints(seg);
    if (!vertical || total <= 1) return total;
    if (line.style.is_object()) {
        if (const auto t = line.style.find("tcy"); t != line.style.end() && py_truthy(*t) && total <= 4) return 1;
    }
    for (const auto& [word, run_style] : line.style_runs) {
        if (word.empty() || !run_style.is_object()) continue;
        const auto t = run_style.find("tcy");
        if (t == run_style.end() || !py_truthy(*t)) continue;
        const std::size_t wlen = utf8_codepoints(word);
        if (wlen <= 1) continue;
        std::size_t pos = 0;
        while ((pos = seg.find(word, pos)) != std::string_view::npos) {
            if (total > wlen - 1) total -= (wlen - 1);
            pos += word.size();
        }
    }
    return std::max<std::size_t>(1, total);
}

const double kFitRatios[48] = {
    0x1.0000000000000p-2, 0x1.0f8e5b9be9bb2p-2, 0x1.200eb51dda99ap-2, 0x1.318fc0f7bb411p-2, 0x1.4421185b7b40dp-2, 0x1.57d3472185d94p-2,
    0x1.6cb7da877268cp-2, 0x1.82e170d4143bbp-2, 0x1.9a63c9eed9e31p-2, 0x1.b353d8f945082p-2, 0x1.cdc7d6fa29b26p-2, 0x1.e9d756ab57ed6p-2,
    0x1.03cdacbdaac53p-1, 0x1.139732eaf01e9p-1, 0x1.24564f6389c4fp-1, 0x1.3619ee8721709p-1, 0x1.48f1e4db6ff86p-1, 0x1.5ceefd2790643p-1,
    0x1.7223076ac5110p-1, 0x1.88a0e8bc049f3p-1, 0x1.a07cac2073d03p-1, 0x1.b9cb9467cd874p-1, 0x1.d4a42f1ea3872p-1, 0x1.f11e68a75a232p-1,
    0x1.07a9d0c5e3ddfp+0, 0x1.17af628d3bbe5p+0, 0x1.28ae30b1db299p+0, 0x1.3ab56055e54eap+0, 0x1.4dd5023481c86p+0, 0x1.621e20f2d70efp+0,
    0x1.77a2d04fb9a0ap+0, 0x1.8e763d3f98503p+0, 0x1.a6acbf0300acep+0, 0x1.c05be946f5c74p+0, 0x1.db9a9f5f40781p+0, 0x1.f88128abdb958p+0,
    0x1.0b94a31dd4871p+1, 0x1.1bd724dfdbcf1p+1, 0x1.2d1696f1c6614p+1, 0x1.3f6258101257fp+1, 0x1.52cab61055c84p+1, 0x1.6760fc68aca4ap+1,
    0x1.7d3783992a621p+1, 0x1.9461c1850b458p+1, 0x1.acf45aca36e9fp+1, 0x1.c70535268828bp+1, 0x1.e2ab8afb3efefp+1, 0x1.0000000000000p+2,
};

std::array<double, 9> fit_linspace9(double span) {
    const double start = -span;
    const double step = (span - start) / 8.0;
    std::array<double, 9> out{};
    for (int i = 0; i < 9; ++i) out[i] = static_cast<double>(i) * step + start;
    out[8] = span;
    return out;
}

std::array<double, 2> fit_ellipse_around(const std::vector<std::array<double, 4>>& rects, double pad, double power_n,
                                         double min_ratio = 0.25, double max_ratio = 4.0) {
    double min_x0 = rects[0][0], max_x1 = rects[0][2], min_y0 = rects[0][1], max_y1 = rects[0][3];
    for (const auto& r : rects) {
        min_x0 = std::min(min_x0, r[0]);
        max_x1 = std::max(max_x1, r[2]);
        min_y0 = std::min(min_y0, r[1]);
        max_y1 = std::max(max_y1, r[3]);
    }
    const double cx = (min_x0 + max_x1) / 2.0;
    const double cy = (min_y0 + max_y1) / 2.0;
    std::vector<std::array<double, 2>> points;
    points.reserve(rects.size() * 4);
    for (const auto& r : rects) points.push_back({r[0] - pad - cx, r[1] - pad - cy});
    for (const auto& r : rects) points.push_back({r[2] + pad - cx, r[1] - pad - cy});
    for (const auto& r : rects) points.push_back({r[0] - pad - cx, r[3] + pad - cy});
    for (const auto& r : rects) points.push_back({r[2] + pad - cx, r[3] + pad - cy});

    double min_px = points[0][0], max_px = points[0][0], min_py = points[0][1], max_py = points[0][1];
    for (const auto& p : points) {
        min_px = std::min(min_px, p[0]);
        max_px = std::max(max_px, p[0]);
        min_py = std::min(min_py, p[1]);
        max_py = std::max(max_py, p[1]);
    }
    const double span_x = (max_px - min_px) != 0.0 ? (max_px - min_px) : 1.0;
    const double span_y = (max_py - min_py) != 0.0 ? (max_py - min_py) : 1.0;
    bool have = false;
    double best_area = 0.0, best_ratio = 1.0, best_b = 1.0;
    std::array<double, 2> best_off{0.0, 0.0};
    std::array<double, 2> centre{0.0, 0.0};
    const auto pow_abs = [](double v, double n) {
        const double a = std::fabs(v);
        return n == 2.0 ? a * a : std::pow(a, n);
    };
    for (const double step : {0.18, 0.05}) {
        const auto xs = fit_linspace9(span_x * step);
        const auto ys = fit_linspace9(span_y * step);
        std::vector<std::array<double, 2>> offs;
        offs.reserve(81);
        for (int r = 0; r < 9; ++r) {
            for (int c = 0; c < 9; ++c) offs.push_back({centre[0] + xs[c], centre[1] + ys[r]});
        }
        for (const double ratio : kFitRatios) {
            if (ratio < min_ratio - 1e-9 || ratio > max_ratio + 1e-9) continue;
            std::size_t k = 0;
            double least = 0.0;
            for (std::size_t o = 0; o < offs.size(); ++o) {
                double need = -std::numeric_limits<double>::infinity();
                for (const auto& p : points) {
                    const double d = pow_abs((p[0] - offs[o][0]) / ratio, power_n) + pow_abs(p[1] - offs[o][1], power_n);
                    need = std::max(need, d);
                }
                if (o == 0 || need < least) {
                    least = need;
                    k = o;
                }
            }
            const double b = std::pow(least, 1.0 / power_n);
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
    return {2.0 * best_ratio * best_b, 2.0 * best_b};
}

double fit_polygon_room(int sides) {
    const int n = sides >= 5 && sides <= 12 ? sides : 8;
    double worst = 1.0;
    const double half = std::numbers::pi / static_cast<double>(n);
    const double c = std::cos(half);
    for (int k = 0; k < n; ++k) {
        const double theta = (static_cast<double>(k) + 0.5) * 2.0 * half;
        const double reach = (std::fabs(std::cos(theta)) + std::fabs(std::sin(theta))) / c;
        worst = std::max(worst, reach);
    }
    return worst * 1.02;
}

}  // namespace

std::array<double, 2> auto_fit_balloon_size(const StoryLine& line) {
    const std::string kind = line.balloon.empty() ? std::string("speech") : line.balloon;
    const bool vertical = line.wrap != "horizontal";
    std::vector<std::string> cols;
    std::size_t start = 0;
    while (start <= line.text.size()) {
        const std::size_t nl = line.text.find('\n', start);
        const std::string seg = nl == std::string::npos ? line.text.substr(start) : line.text.substr(start, nl - start);
        if (!seg.empty()) cols.push_back(seg);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    if (cols.empty()) cols.emplace_back(" ");

    const double default_em = kind == "sfx" ? 12.0 : 5.0;
    const double em = style_number(line, "size_mm").value_or(default_em);
    const double leading = style_number(line, "leading").value_or(0.4);
    const double tracking = std::max(0.0, style_number(line, "tracking").value_or(0.0));
    const double outline_extra = 2.0 * std::max(0.0, style_number(line, "outline_mm").value_or(0.0));

    // Scale boost from any enlarged style_runs (`scale > 1`).
    double max_run_scale = 1.0;
    for (const auto& [word, run_style] : line.style_runs) {
        (void)word;
        if (run_style.is_object() && run_style.contains("scale") && run_style["scale"].is_number()) {
            max_run_scale = std::max(max_run_scale, run_style["scale"].get<double>());
        }
    }
    const double cell_em = em * std::min(2.0, max_run_scale);

    std::vector<std::size_t> lengths;
    lengths.reserve(cols.size());
    std::size_t longest = 1;
    for (const std::string& col : cols) {
        const std::size_t len = std::max<std::size_t>(1, effective_cells(col, line, vertical));
        lengths.push_back(len);
        longest = std::max(longest, len);
    }
    const double count = static_cast<double>(cols.size());
    const double across = cell_em * count + cell_em * leading * (count - 1.0) + outline_extra;
    const double along = cell_em * (static_cast<double>(longest) + (longest > 1 ? tracking * static_cast<double>(longest - 1) : 0.0)) + outline_extra;
    // Leave 4% breathing room along the line axis so proportional/yakumono metrics never wrap a 1-char orphan.
    const double text_w = vertical ? across : along * 1.04;
    const double text_h = vertical ? along * 1.04 : across;

    if (kind == "sfx") return {py_round(text_w, 2), py_round(text_h, 2)};

    constexpr double kLegacyFitPad = 0.15;
    const double fit_pad = std::clamp(style_number(line, "padding_em").value_or(kCommercialPadEm), 0.05, 1.5);
    std::string align = "top";
    if (line.style.is_object() && line.style.contains("align") && line.style["align"].is_string()) {
        align = line.style["align"].get<std::string>();
    } else if (vertical && (kind == "speech" || kind == "thought" || kind == "whisper") && cols.size() >= 2) {
        align = "center";
    }

    std::array<double, 2> out{text_w, text_h};
    const bool oval_or_shout = (kind == "speech" || kind == "thought" || kind == "whisper" || kind == "shout");
    if (oval_or_shout) {
        std::vector<std::array<double, 4>> rects;
        rects.reserve(cols.size());
        for (std::size_t i = 0; i < cols.size(); ++i) {
            const double span = cell_em * (static_cast<double>(lengths[i]) + (lengths[i] > 1 ? tracking * static_cast<double>(lengths[i] - 1) : 0.0)) * 1.04 +
                                outline_extra;
            if (vertical) {
                const double x1 = text_w - static_cast<double>(i) * cell_em * (1.0 + leading);
                const double y0 = align == "center" ? (text_h - span) * 0.5 : align == "bottom" ? (text_h - span) : 0.0;
                rects.push_back({x1 - cell_em, y0, x1, y0 + span});
            } else {
                const double y0 = static_cast<double>(i) * cell_em * (1.0 + leading);
                const double x0 = align == "center" ? (text_w - span) * 0.5 : align == "right" ? (text_w - span) : 0.0;
                rects.push_back({x0, y0, x0 + span, y0 + cell_em});
            }
        }
        const bool fuller = (kind == "speech" || kind == "thought" || kind == "whisper") && letters_in_oval(line);
        const double pwr = fuller ? 2.6 : 2.0;
        const auto oval_legacy = fit_ellipse_around(rects, cell_em * kLegacyFitPad, pwr);
        double keep = 1.0;
        if (kind == "shout") {
            const double spike = std::clamp(style_number(line, "spike_depth").value_or(0.26), 0.05, 0.6);
            keep = 1.0 - spike - 0.02;
            const auto oval_shout = fit_ellipse_around(rects, cell_em * fit_pad, 2.0);
            out = {oval_shout[0] / keep, oval_shout[1] / keep};
        } else if (fuller) {
            keep = kOvalRoom;
            out = {oval_legacy[0] / keep, oval_legacy[1] / keep};
            if (fit_pad > kLegacyFitPad + 1e-6) {
                // Measure directly against the drawn true L2 ellipse so 45-degree diagonal corners keep full fit_pad room,
                // and keep single-column vertical ovals plump (preventing 1:4 cucumber shapes on whisper/speech).
                const double min_ratio = vertical ? (kind == "whisper" ? 0.46 : 0.40) : 0.25;
                const double max_ratio = !vertical ? (kind == "whisper" ? 2.15 : 2.50) : 4.0;
                const auto oval_true = fit_ellipse_around(rects, cell_em * fit_pad, 2.0, min_ratio, max_ratio);
                out = {oval_true[0] * 1.015, oval_true[1] * 1.015};
            }
        } else {
            const auto oval_true = fit_ellipse_around(rects, cell_em * fit_pad, 2.0);
            out = oval_true;
        }
    } else if (kind == "capsule") {
        const double fit = cell_em * fit_pad;
        const double narrow = std::min(text_w, text_h);
        const double longer = std::max(text_w, text_h);
        const double radius = narrow / 2.0 + fit + cell_em * 0.3;
        const double corner = narrow / 2.0 + fit;
        const double into = std::sqrt(std::max(0.0, radius * radius - corner * corner));
        const double length = std::max(2.0 * radius, longer + 2.0 * fit + 2.0 * (radius - into));
        out = text_w <= text_h ? std::array<double, 2>{2.0 * radius, length} : std::array<double, 2>{length, 2.0 * radius};
    } else if (kind == "polygon") {
        const double fit = cell_em * fit_pad;
        const int sides = static_cast<int>(style_number(line, "sides").value_or(8.0));
        const double grow = fit_polygon_room(sides);
        out = {(text_w + 2.0 * fit) * grow, (text_h + 2.0 * fit) * grow};
    } else if (is_symbol(kind)) {
        const double fit = cell_em * fit_pad;
        const double grow = kind == "diamond" ? 2.05 : kind == "heart" ? 1.65 : 1.85;
        out = {(text_w + 2.0 * fit) * grow, (text_h + 2.0 * fit) * grow};
    } else {
        double pad = (kind == "none" || kind == "aside") ? 0.0 : std::max(cell_em / 4.0, cell_em * fit_pad);
        if (kind == "dotted_box" || kind == "tone_box" || kind == "fancy_box") pad = std::max(cell_em * 0.75, cell_em * fit_pad * 1.35);
        if (kind == "electric") {
            out = {(text_w + 2.0 * pad) / 0.76, (text_h + 2.0 * pad) / 0.76};
        } else {
            out = {text_w + 2.0 * pad, text_h + 2.0 * pad};
        }
    }

    // Add drip height below the balloon body when style.drip_mm > 0.
    if (const auto drip = style_number(line, "drip_mm"); drip && *drip > 0.0 && kind != "dotted_box" && kind != "flash" && kind != "picture" && kind != "none") {
        out[1] += std::min(*drip, 30.0);
    }
    return {py_round(std::max(4.0, out[0]), 2), py_round(std::max(4.0, out[1]), 2)};
}

}  // namespace genko::core
