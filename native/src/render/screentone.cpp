#include "render/screentone.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>

#include "core/error.hpp"
#include "core/pyconv.hpp"
#include "core/pynum.hpp"
#include "core/pyops.hpp"
#include "render/matting.hpp"
#include "render/selection_ext.hpp"
#include "render/tones.hpp"

namespace genko::render::screentone {

using core::Json;

namespace {

const char* const kKnown[] = {"black",
                              "white",
                              "line_threshold",
                              "line_contrast",
                              "steps",
                              "lpi",
                              "angle",
                              "screen",
                              "face_light",
                              "smooth",
                              "mode",
                              "preset",
                              "descreen",
                              "hysteresis",
                              "weak_line_threshold",
                              "weak_line_contrast",
                              "dot_shape"};

double default_of(std::string_view name) {
    if (name == "black") return 40;
    if (name == "white") return 225;
    if (name == "line_threshold") return 110;
    if (name == "line_contrast") return 45;
    if (name == "lpi") return 60.0;
    if (name == "angle") return 45.0;
    if (name == "face_light") return 0.6;
    if (name == "smooth") return 1.0;
    if (name == "weak_line_threshold") return 150.0;
    if (name == "weak_line_contrast") return 20.25;
    throw core::Error("value", "no finish setting " + std::string(name));
}

// One "L" picture's bytes through a function of each value (Image.point(lambda v: …) on "L").
Image mapped(const Image& grey, const std::function<int(int)>& fn) { return grey.point(fn); }

// screentone._max_filter: the brightest value in a size×size square around each pixel, the edges repeated outwards
// (a row pass, then a column pass).
Image max_filter(const Image& grey, int size) {
    const std::string pixels = grey.tobytes();
    const int width = grey.width();
    const int height = grey.height();
    const int r = size / 2;
    std::string rows(pixels.size(), '\0');
    for (int y = 0; y < height; ++y) {
        const auto* row = reinterpret_cast<const unsigned char*>(pixels.data()) + static_cast<std::size_t>(y) * width;
        for (int x = 0; x < width; ++x) {
            unsigned char best = 0;
            for (int k = x - r; k <= x + r; ++k) best = std::max(best, row[std::clamp(k, 0, width - 1)]);
            rows[static_cast<std::size_t>(y) * width + x] = static_cast<char>(best);
        }
    }
    std::string out(pixels.size(), '\0');
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            unsigned char best = 0;
            for (int k = y - r; k <= y + r; ++k) {
                const std::size_t at = static_cast<std::size_t>(std::clamp(k, 0, height - 1)) * width + x;
                best = std::max(best, static_cast<unsigned char>(rows[at]));
            }
            out[static_cast<std::size_t>(y) * width + x] = static_cast<char>(best);
        }
    }
    return Image::frombytes("L", grey.size(), out);
}

Image continuous_levels(const Image& grey, const Finish& finish) {
    const double lo = finish.number("black");
    const double hi = finish.number("white");
    const double span = std::max(1.0, hi - lo);
    std::vector<int> table(256, 0);
    for (int v = 0; v < 256; ++v) {
        if (v <= lo) {
            table[static_cast<std::size_t>(v)] = 0;
        } else if (v >= hi) {
            table[static_cast<std::size_t>(v)] = 255;
        } else {
            table[static_cast<std::size_t>(v)] =
                static_cast<int>(std::clamp<std::int64_t>(core::py_round_int(255.0 * (v - lo) / span), 0, 255));
        }
    }
    return grey.point(table);
}

Image continuous_am(const Image& levels, int dpi, double lpi, double angle, Point origin, std::string_view shape) {
    const Size size = levels.size();
    const auto [m, n] = tones::screen_vector(dpi, lpi, angle);
    const auto tile = tones::threshold_tile(m, n, shape);
    const int t = tile->width();
    const std::string cells = tile->tobytes();
    const std::string px = levels.tobytes();
    const int ox = ((origin.x % t) + t) % t;
    const int oy = ((origin.y % t) + t) % t;
    std::string out(static_cast<std::size_t>(size.width) * size.height, '\0');
    for (int y = 0; y < size.height; ++y) {
        const std::size_t trow = static_cast<std::size_t>((y + oy) % t) * t;
        const std::size_t row = static_cast<std::size_t>(y) * size.width;
        for (int x = 0; x < size.width; ++x) {
            const unsigned char lv = static_cast<unsigned char>(px[row + x]);
            if (lv == 0) {
                out[row + x] = '\0';
            } else if (lv == 255) {
                out[row + x] = static_cast<char>(255);
            } else {
                const std::int64_t cov = std::clamp<std::int64_t>(core::py_round_int((255 - lv) * 256.0 / 255.0), 0, 256);
                const unsigned char tv = static_cast<unsigned char>(cells[trow + static_cast<std::size_t>((x + ox) % t)]);
                out[row + x] = static_cast<char>(tv < cov ? 0 : 255);
            }
        }
    }
    return Image::frombytes("L", size, out);
}

}  // namespace

Finish Finish::from_dict(const Json& data) {
    Finish out;
    if (!data.is_object() || data.empty()) return out;  // (the caller has made it a dict: {**style, **layer.finish})
    const auto preset_it = data.find("preset");
    if (preset_it != data.end() && *preset_it == Json("manga_rich")) {
        out.steps_ = {0.07, 0.15, 0.25, 0.38, 0.54, 0.72};
        out.values_["descreen"] = "guided";
        out.values_["hysteresis"] = true;
    }
    for (const auto& [key, value] : data.items()) {
        if (value.is_null() || std::find(std::begin(kKnown), std::end(kKnown), key) == std::end(kKnown)) continue;
        out.values_[key] = value;
    }
    if (out.values_.contains("steps")) {
        std::vector<double> steps;
        for (const Json& s : core::iterate(out.values_["steps"])) {
            if (const double v = core::to_float(s); 0 < v && v < 1) steps.push_back(core::to_float(s));
        }
        std::sort(steps.begin(), steps.end());
        if (!steps.empty()) out.steps_ = std::move(steps);
    }
    return out;
}

double Finish::number(const char* name) const {
    const auto it = values_.find(name);
    if (it == values_.end()) {
        if (std::string_view(name) == "weak_line_threshold") return std::min(185.0, number("line_threshold") + 40.0);
        if (std::string_view(name) == "weak_line_contrast") return std::max(12.0, number("line_contrast") * 0.45);
        return default_of(name);
    }
    if (it->is_boolean()) return it->get<bool>() ? 1.0 : 0.0;
    if (it->is_number()) return it->get<double>();
    throw core::Error("value", std::string("the finish's ") + name + " is not a number");
}

bool Finish::fm() const {
    const auto it = values_.find("screen");
    return it != values_.end() && *it == Json("fm");
}

std::string Finish::mode() const {
    const auto it = values_.find("mode");
    if (it != values_.end() && it->is_string()) {
        const std::string m = it->get<std::string>();
        if (m == "continuous" || m == "grayscale" || m == "steps") return m;
    }
    return "steps";
}

std::string Finish::descreen() const {
    const auto it = values_.find("descreen");
    if (it != values_.end() && it->is_string()) {
        const std::string d = it->get<std::string>();
        if (d == "guided" || d == "none" || d == "gaussian") return d;
    }
    return "gaussian";
}

bool Finish::hysteresis() const {
    const auto it = values_.find("hysteresis");
    if (it != values_.end()) return core::py_truthy(*it);
    return false;
}

std::string Finish::dot_shape() const {
    const auto it = values_.find("dot_shape");
    if (it != values_.end() && it->is_string()) {
        const std::string s = it->get<std::string>();
        const auto& allowed = tones::dot_shapes();
        if (std::find(allowed.begin(), allowed.end(), s) != allowed.end()) return s;
    }
    return "round";
}

Image line_mask(const Image& grey, const Finish& finish, int dpi) {
    const int size = static_cast<int>(std::max<std::int64_t>(3, core::py_round_int(dpi / 100.0) * 2 + 1));
    const Image local_max = max_filter(grey, size);
    const Image contrast = chops::subtract(local_max, grey);
    const double threshold = finish.number("line_threshold");
    const Image dark = mapped(grey, [threshold](int v) { return v < threshold ? 255 : 0; });
    const double strong_at = finish.number("line_contrast");
    const Image strong = mapped(contrast, [strong_at](int v) { return v >= strong_at ? 255 : 0; });
    const Image seed = chops::multiply(dark, strong);
    if (!finish.hysteresis()) return seed;

    const double weak_thresh = finish.number("weak_line_threshold");
    const double weak_at = finish.number("weak_line_contrast");
    const int w = grey.width();
    const int h = grey.height();
    const std::string g_px = grey.tobytes();
    const std::string c_px = contrast.tobytes();
    std::string out = seed.tobytes();
    std::deque<std::size_t> queue;
    const std::size_t total = static_cast<std::size_t>(w) * h;
    for (std::size_t idx = 0; idx < total; ++idx) {
        if (static_cast<unsigned char>(out[idx]) > 0) queue.push_back(idx);
    }
    while (!queue.empty()) {
        const std::size_t cur = queue.front();
        queue.pop_front();
        const int cx = static_cast<int>(cur % static_cast<std::size_t>(w));
        const int cy = static_cast<int>(cur / static_cast<std::size_t>(w));
        for (int dy = -1; dy <= 1; ++dy) {
            const int ny = cy + dy;
            if (ny < 0 || ny >= h) continue;
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= w) continue;
                const std::size_t nidx = static_cast<std::size_t>(ny) * w + nx;
                if (static_cast<unsigned char>(out[nidx]) != 0) continue;
                const unsigned char gv = static_cast<unsigned char>(g_px[nidx]);
                const unsigned char cv = static_cast<unsigned char>(c_px[nidx]);
                if (gv < weak_thresh && cv >= weak_at) {
                    out[nidx] = static_cast<char>(255);
                    queue.push_back(nidx);
                }
            }
        }
    }
    return Image::frombytes("L", grey.size(), out);
}

Image dots(double coverage, Size size, int dpi, double lpi, double angle, Point origin, std::string_view shape) {
    const std::int64_t level = std::max<std::int64_t>(0, std::min<std::int64_t>(256, core::py_round_int(coverage * 256)));
    const auto [m, n] = tones::screen_vector(dpi, lpi, angle);
    const auto tile = tones::threshold_tile(m, n, shape);
    const int t = tile->width();
    const std::string cells = tile->tobytes();
    const int ox = ((origin.x % t) + t) % t;
    const int oy = ((origin.y % t) + t) % t;
    std::string out(static_cast<std::size_t>(size.width) * size.height, '\0');
    for (int y = 0; y < size.height; ++y) {
        const std::size_t row = static_cast<std::size_t>((y + oy) % t) * t;
        for (int x = 0; x < size.width; ++x) {
            const auto value = static_cast<unsigned char>(cells[row + static_cast<std::size_t>((x + ox) % t)]);
            out[static_cast<std::size_t>(y) * size.width + x] = static_cast<char>(value < level ? 0 : 255);
        }
    }
    return Image::frombytes("L", size, out);
}

Image noise(double coverage, Size size) {
    return Image::create("L", size, Ink(static_cast<int>(core::py_round_int(255 * (1 - coverage))))).convert("1").convert("L");
}

namespace {

// screentone.quantize: (the proof grey, [(coverage, region mask)] for each tone step).
std::pair<Image, std::vector<std::pair<double, Image>>> quantize(const Image& grey, const Finish& finish) {
    const std::vector<double>& steps = finish.steps();
    const double lo = finish.number("black");
    const double hi = finish.number("white");
    struct Band {
        double cov;
        std::int64_t a;
        std::int64_t b;
    };
    std::vector<Band> bands;
    const double span = (hi - lo) / static_cast<double>(steps.size());
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const double cov = steps[steps.size() - 1 - i];
        bands.push_back(Band{cov, core::py_round_int(lo + static_cast<double>(i) * span),
                             core::py_round_int(lo + static_cast<double>(i + 1) * span)});
    }
    std::vector<int> table;
    for (int v = 0; v < 256; ++v) {
        if (v <= lo) {
            table.push_back(0);
        } else if (v >= hi) {
            table.push_back(255);
        } else {
            double cov = steps.front();
            for (const Band& band : bands) {
                if (band.a < v && v <= band.b) {
                    cov = band.cov;
                    break;
                }
            }
            table.push_back(static_cast<int>(core::py_round_int(255 * (1 - cov))));
        }
    }
    Image proof = grey.point(table);
    std::vector<std::pair<double, Image>> regions;
    for (const Band& band : bands) {
        regions.emplace_back(band.cov, mapped(grey, [&band](int v) { return band.a < v && v <= band.b ? 255 : 0; }));
    }
    return {std::move(proof), std::move(regions)};
}

}  // namespace

Image finish_gray(const Image& grey_in, const Finish& finish, int dpi, bool screen, Point origin, const Image* faces,
                  const Image* dark, const Image* light) {
    const Image grey = grey_in.convert("L");
    const Image lines = line_mask(grey, finish, dpi);
    Image toned = grey;
    if (const double smooth = finish.number("smooth"); smooth > 0) {
        const std::string how = finish.descreen();
        if (how == "guided" && grey.width() > 1 && grey.height() > 1) {
            const std::vector<float> src = selection_ext::from_l(grey);
            const std::size_t r = static_cast<std::size_t>(std::max<std::int64_t>(1, core::py_round_int(smooth * dpi / 300.0)));
            const std::vector<float> filtered = matting::guided_filter_gray(
                src, src, static_cast<std::size_t>(grey.width()), static_cast<std::size_t>(grey.height()), r, 0.0025f);
            toned = selection_ext::to_l(filtered, grey.size());
        } else if (how != "none") {
            // (the picture's own dots and grain would beat against the screen: even them out first)
            toned = grey.filter(Filter::gaussian_blur(core::py_max(0.3, smooth * dpi / 600)));
        }
    }
    if (dark != nullptr) {  // (clothes printed solid black: their darker half goes to black, highlights stay)
        const Image solid = mapped(toned, [](int v) { return v < 160 ? 0 : v; });
        toned = composite(solid, toned, dark->convert("L").resize(toned.size()));
    }
    if (light != nullptr) {  // (clothes printed white: only their lines and deepest shadows stay)
        const double lo = finish.number("black");
        const Image paper = mapped(toned, [lo](int v) { return v <= lo ? v : 255; });
        toned = composite(paper, toned, light->convert("L").resize(toned.size()));
    }
    if (faces != nullptr && finish.number("face_light") > 0) {
        const double keep = core::py_max(0.0, core::py_min(1.0, finish.number("face_light")));
        const double lo = finish.number("black");
        const Image lifted = mapped(toned, [lo, keep](int v) {
            return v <= lo ? v : static_cast<int>(core::py_round_int(255 - (255 - v) * (1 - keep)));
        });
        toned = composite(lifted, toned, faces->convert("L").resize(toned.size()));
    }
    const std::string mode = finish.mode();
    const std::string shape = finish.dot_shape();
    if (mode == "grayscale") {
        const Image levels = continuous_levels(toned, finish);
        return chops::darker(levels, chops::invert(lines));
    }
    if (mode == "continuous") {
        const Image levels = continuous_levels(toned, finish);
        if (!screen) return chops::darker(levels, chops::invert(lines));
        const Image out = finish.fm() ? levels.convert("1").convert("L")
                                      : continuous_am(levels, dpi, finish.number("lpi"), finish.number("angle"), origin, shape);
        return chops::darker(out, chops::invert(lines));
    }
    auto [proof, regions] = quantize(toned, finish);
    if (!screen) return chops::darker(proof, chops::invert(lines));
    Image out = mapped(proof, [](int v) { return v == 0 ? 0 : 255; });  // solid black and paper
    for (const auto& [cov, region] : regions) {
        const Image tone = finish.fm() ? noise(cov, grey.size())
                                       : dots(cov, grey.size(), dpi, finish.number("lpi"), finish.number("angle"), origin, shape);
        out = composite(tone, out, region);  // (where the region is on, the tone)
    }
    return chops::darker(out, chops::invert(lines));
}

}  // namespace genko::render::screentone
