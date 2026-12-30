// 入稿前の点検 (Python's genko/checks.py and the preflight of genko/studio/preflight.py that checks.book folds in).
// Each check in Python's order, with Python's words, numbers and exceptions (core/pyops.hpp: dict.get, float(),
// iteration and equality as Python has them).

#include "formats/checks.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/balloon_tails.hpp"
#include "core/command_bus.hpp"
#include "core/error.hpp"
#include "core/font_catalog.hpp"
#include "core/fukidashi.hpp"
#include "core/paths.hpp"
#include "core/placement.hpp"
#include "core/pyconv.hpp"
#include "core/pynum.hpp"
#include "core/pyops.hpp"
#include "core/ruby.hpp"
#include "core/smart.hpp"
#include "core/type_text.hpp"
#include "render/font_files.hpp"
#include "render/image.hpp"
#include "render/not_yet_ported.hpp"
#include "render/page.hpp"
#include "render/png.hpp"
#include "render/text/balloons.hpp"
#include "render/psd_image.hpp"
#include "render/selection.hpp"
#include "render/text/fonts.hpp"
#include "render/text/lettering.hpp"
#include "render/tones.hpp"
#include "storage/asset_store.hpp"
#include "storage/fsutil.hpp"

namespace genko::formats::checks {

namespace fs = std::filesystem;
using core::Json;
using core::LayerKind;
using core::LayerRole;
using core::Num;

namespace {

// f"{x:.<places>f}" (Python's and printf's fixed notation round the exact binary value the same way)
std::string fixed(double x, int places) {
    char buf[512];
    const auto r = std::to_chars(buf, buf + sizeof buf, x, std::chars_format::fixed, places);
    return std::string(buf, r.ptr);
}

std::string num(const Num& n) { return n.repr(); }

// The characters of a UTF-8 text (Python's str is a sequence of code points).
std::vector<std::string_view> chars(std::string_view text) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t n = 1;
        while (i + n < text.size() && (static_cast<unsigned char>(text[i + n]) & 0xC0) == 0x80) ++n;
        out.push_back(text.substr(i, n));
        i += n;
    }
    return out;
}

// text[:n]
std::string head(std::string_view text, std::size_t n) {
    std::string out;
    const auto all = chars(text);
    for (std::size_t i = 0; i < all.size() && i < n; ++i) out += all[i];
    return out;
}

// x.get(key) or fallback, as str(): the value's str when it is truthy.
std::string str_or(const Json* value, const std::string& fallback) {
    return value != nullptr && core::py_truthy(*value) ? core::py_str(*value) : fallback;
}

// [round(float(v), 2) for v in box] if box else None
Json box_json(const std::vector<double>& box) {
    if (box.empty()) return nullptr;
    Json out = Json::array();
    for (const double v : box) out.push_back(core::py_round(v, 2));
    return out;
}

Json box_json(const Json& box) {
    if (!core::py_truthy(box)) return nullptr;
    std::vector<double> values;
    for (const Json& v : core::iterate(box)) values.push_back(core::to_float(v));
    return box_json(values);
}

// checks._issue
Json issue(const char* level, const char* code, const core::Page& page, const std::string& message, Json box = nullptr,
           const char* kind = "page", Json target_id = nullptr) {
    return Json{{"level", level},
                {"code", code},
                {"page", page.index.json()},
                {"message", message},
                {"box", std::move(box)},
                {"target", Json{{"kind", kind}, {"id", std::move(target_id)}}}};
}

// checks._overlap
double overlap(const std::array<double, 4>& a, const std::array<double, 4>& b) {
    const double w = core::py_min(a[0] + a[2], b[0] + b[2]) - core::py_max(a[0], b[0]);
    const double h = core::py_min(a[1] + a[3], b[1] + b[3]) - core::py_max(a[1], b[1]);
    return core::py_max(0.0, w) * core::py_max(0.0, h);
}

// Image.open(bytes).width / .size: a PNG's from its header, any other picture as it opens (its errors and
// NotYetPorted("image_format") as render::open_image raises them).
std::pair<std::int64_t, std::int64_t> picture_size(std::string_view bytes) {
    static constexpr std::string_view kSignature{"\x89PNG\r\n\x1a\n", 8};
    if (bytes.size() >= 24 && bytes.substr(0, 8) == kSignature && bytes.substr(12, 4) == "IHDR") {
        const auto be32 = [&](std::size_t at) {
            std::int64_t v = 0;
            for (std::size_t i = 0; i < 4; ++i) v = (v << 8) | static_cast<unsigned char>(bytes[at + i]);
            return v;
        };
        return {be32(16), be32(20)};
    }
    if (bytes.substr(0, 4) == "8BPS") {  // (a PSD's size from its header, as Image.open reads it: no pixel decoded)
        const render::Size size = render::psd_image_size(bytes, render::kPillowOpenLimits);
        return {size.width, size.height};
    }
    const render::Image image = render::open_image(bytes, render::kPillowOpenLimits);
    return {image.width(), image.height()};
}

// checks._text_size_mm: the size the lettering ends up at in its balloon (mm), or nothing when it cannot be measured
// (what this build does not letter yet is said, not passed over).
std::optional<double> text_size_mm(const core::StoryLine& line) {
    try {
        const auto [image, em] = render::text::text_image(line, 150);
        (void)image;
        return static_cast<double>(em) / 150 * 25.4;
    } catch (const render::NotYetPorted&) {
        throw;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

// A layer's pixels (raster_png; and the precise colour pixels of this build, which Python's books do not have).
bool has_pixels(const core::Layer& layer) {
    return (layer.raster_png && !layer.raster_png->empty()) || (layer.color_raster && !layer.color_raster->empty());
}

bool prints(const core::Layer& layer) { return layer.exportable && layer.role != LayerRole::Name && layer.role != LayerRole::Draft; }

// studio.finish.regions_stale: the faces were reported on art that is no longer the adopted one.
bool regions_stale(const Json& panel) {
    const Json* adopted = core::dict_get(panel, "adopted");
    Json art = nullptr;
    if (adopted != nullptr && core::py_truthy(*adopted)) {
        if (const Json* a = core::dict_get(*adopted, "art")) art = *a;
    }
    const Json* regions = core::dict_get(panel, "regions");
    const Json* regions_for = core::dict_get(panel, "regions_for");
    return regions != nullptr && core::py_truthy(*regions) && regions_for != nullptr && core::py_truthy(*regions_for) && core::py_truthy(art) &&
           !core::py_equals(*regions_for, art);
}

// checks._cut_faces: reported faces and people the panel's edge cuts — how far out, and the offset that brings them back.
void cut_faces(const core::Page& page, Json& out) {
    for (const core::Frame* frame : page.leaf_frames()) {
        const Json panel = frame->panel && core::py_truthy(*frame->panel) ? *frame->panel : Json::object();
        const core::Rect box = core::clip_box(page, frame, frame->bleed ? "bleed" : "frame");
        const double bx = box.x.value(), by = box.y.value(), bw = box.width.value(), bh = box.height.value();
        const Json regions = core::py_get(panel, "regions", Json::array());
        const auto quad = [](const Json* rect) { return rect != nullptr && rect->is_array() && rect->size() == 4; };
        std::vector<Json> faces;
        for (const Json& r : core::iterate(regions)) {
            const Json* kind = core::dict_get(r, "kind");
            if (kind != nullptr && core::is_one_of(*kind, {"face", "head"}) && quad(core::dict_get(r, "rect_mm"))) faces.push_back(r);
        }
        for (const Json& region : core::iterate(regions)) {
            const Json* rect = core::dict_get(region, "rect_mm");
            const Json* kind = core::dict_get(region, "kind");
            if (kind == nullptr || !core::is_one_of(*kind, {"face", "head", "person", "body"}) || !quad(rect)) continue;
            const std::vector<double> v = core::unpack_floats(*rect, 4);
            const double x = v[0], y = v[1], w = v[2], h = v[3];
            const double left = bx - x, top = by - y;
            const double right = x + w - (bx + bw), bottom = y + h - (by + bh);
            const double worst = core::py_max(core::py_max(core::py_max(left, top), right), bottom);
            const bool face = core::is_one_of(*kind, {"face", "head"});
            if (worst <= (face ? 0.5 : core::py_max(3.0, 0.15 * core::py_max(w, h)))) continue;
            if (!face) {
                const Json* chr = core::dict_get(region, "char");
                bool inside = false;
                for (const Json& f : faces) {
                    if (chr != nullptr && core::py_truthy(*chr)) {
                        const Json* other = core::dict_get(f, "char");
                        if (core::py_equals(other != nullptr ? *other : Json(nullptr), *chr)) {
                            inside = true;
                            break;
                        }
                    }
                    std::vector<double> fr;
                    for (const Json& n : core::iterate(core::subscript(f, "rect_mm"))) fr.push_back(core::to_float(n));
                    if (fr.size() != 4) core::raise_index_error("tuple index out of range");
                    if (overlap({x, y, w, h}, {fr[0], fr[1], fr[2], fr[3]}) > 0) {
                        inside = true;
                        break;
                    }
                }
                if (inside) continue;  // (a body cut by the edge with its face inside: the usual framing, the face is checked alone)
            }
            const double dx = (left > 0 ? left : 0.0) - (right > 0 ? right : 0.0);
            const double dy = (top > 0 ? top : 0.0) - (bottom > 0 ? bottom : 0.0);
            const std::string who = str_or(core::dict_get(region, "char"), "");
            const std::string slot = str_or(core::dict_get(panel, "slot"), frame->id);
            out.push_back(issue("warning", "cut_by_panel", page,
                                num(page.index) + " ページのコマ " + slot + " で" + who + "の" + (face ? "顔" : "人物") + "が枠で " + fixed(worst, 0) +
                                    " mm 切れている。set_placement の offset_mm を今の値から [" + fixed(dx, 1) + ", " + fixed(dy, 1) +
                                    "] ずらす（入らなければ scale を下げる）",
                                box_json(std::vector<double>{x, y, w, h}), "frame", frame->id));
        }
    }
}

// checks._moire: two dot or line tones over the same place at different angles or line counts beat into a moiré in
// print (found from the tones' masks at a coarse size).
void moire(const core::Page& page, Json& out) {
    std::vector<const core::Layer*> screens;
    for (const core::Layer& layer : page.layers) {
        const bool screen = layer.screen && core::py_truthy(*layer.screen);
        if (layer.visible && layer.exportable && (layer.kind == LayerKind::Tone || layer.role == LayerRole::Tone || screen)) screens.push_back(&layer);
    }
    if (screens.size() < 2) return;
    constexpr int dpi = 20;
    const render::Size size{static_cast<int>(std::max<std::int64_t>(1, core::py_round_int(page.spec.width_mm.value() / 25.4 * dpi))),
                            static_cast<int>(std::max<std::int64_t>(1, core::py_round_int(page.spec.height_mm.value() / 25.4 * dpi)))};
    struct Look {
        const core::Layer* layer;
        Json pattern;
        double lpi;
        double angle;
    };
    std::vector<Look> looks;
    std::vector<render::Image> masks;
    for (const core::Layer* layer : screens) {
        render::Image where;
        if (layer->screen && core::py_truthy(*layer->screen)) {
            const Json& spec = *layer->screen;
            looks.push_back(Look{layer, core::py_get(spec, "pattern", Json("dot")), core::to_float(core::py_get(spec, "lpi", Json(60))),
                                 core::py_fmod(core::to_float(core::py_get(spec, "angle", Json(45))), 90.0)});
            where = render::layer_image(page, *layer, dpi).getchannel(3);
        } else {
            const render::tones::Settings st = render::tones::settings(*layer);
            if (!core::is_one_of(st.pattern, {"dot", "line", "cross"})) continue;
            looks.push_back(Look{layer, st.pattern, st.lpi, core::py_fmod(st.angle, 90.0)});
            where = render::tone_mask(page, *layer, size, dpi);
        }
        masks.push_back(std::move(where));
    }
    for (std::size_t i = 0; i < looks.size(); ++i) {
        for (std::size_t j = i + 1; j < looks.size(); ++j) {
            const Look& a = looks[i];
            const Look& b = looks[j];
            const bool same = core::py_equals(a.pattern, b.pattern) && a.lpi == b.lpi && a.angle == b.angle;
            if (same || masks[i].size() != masks[j].size()) continue;
            const std::string mi = masks[i].tobytes();
            const std::string mj = masks[j].tobytes();
            const int w = masks[i].width();
            std::int64_t count = 0;
            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            for (std::size_t k = 0; k < mi.size(); ++k) {
                if (static_cast<unsigned char>(mi[k]) > 20 && static_cast<unsigned char>(mj[k]) > 20) {
                    const int x = static_cast<int>(k % static_cast<std::size_t>(w));
                    const int y = static_cast<int>(k / static_cast<std::size_t>(w));
                    if (count == 0) {
                        x0 = x1 = x;
                        y0 = y1 = y;
                    } else {
                        x0 = std::min(x0, x);
                        x1 = std::max(x1, x);
                        y0 = std::min(y0, y);
                        y1 = std::max(y1, y);
                    }
                    ++count;
                }
            }
            if (count < 4) continue;
            const std::vector<double> box{static_cast<double>(x0) / dpi * 25.4, static_cast<double>(y0) / dpi * 25.4,
                                          static_cast<double>(x1 - x0 + 1) / dpi * 25.4, static_cast<double>(y1 - y0 + 1) / dpi * 25.4};
            const std::string ta = a.layer->title.empty() ? std::string("トーン") : a.layer->title;
            const std::string tb = b.layer->title.empty() ? std::string("トーン") : b.layer->title;
            out.push_back(issue("warning", "tone_moire", page, "トーン「" + ta + "」と「" + tb + "」が重なっていて、線数か角度が違う（印刷でモアレが出る）",
                                box_json(box), "layer", b.layer->id));
        }
    }
}

// Python's min(items) and max(items) of floats (the first unless a later one is smaller / larger).
double py_min_of(const std::vector<double>& items) {
    double out = items.front();
    for (const double v : items) {
        if (v < out) out = v;
    }
    return out;
}
double py_max_of(const std::vector<double>& items) {
    double out = items.front();
    for (const double v : items) {
        if (v > out) out = v;
    }
    return out;
}

// --- the studio's preflight ------------------------------------------------------------------------------------------

// A Python dict keyed by JSON values (1, 1.0 and True are one key): the first key kept, the last value.
struct PyDict {
    std::vector<std::pair<Json, Json>> items;

    const Json* find(const Json& key) const {
        core::require_hashable(key);
        for (const auto& [k, v] : items) {
            if (core::py_equals(k, key)) return &v;
        }
        return nullptr;
    }
    void set(const Json& key, const Json& value) {
        core::require_hashable(key);
        for (auto& [k, v] : items) {
            if (core::py_equals(k, key)) {
                v = value;
                return;
            }
        }
        items.emplace_back(key, value);
    }
};

// sorted(): str by code point, numbers by value; Python's TypeError between the two.
bool py_sort_less(const Json& a, const Json& b) {
    if (a.is_string() && b.is_string()) return a.get_ref<const std::string&>() < b.get_ref<const std::string&>();
    if (a.is_string() || b.is_string()) {
        throw core::PyTypeError(std::string("'<' not supported between instances of '") + core::py_type_name(b) + "' and '" +
                                core::py_type_name(a) + "'");
    }
    return core::py_less(a, b);
}

Json pf_issue(const char* code, const char* severity, const std::string& path, const std::string& message, const char* hint = "") {
    return Json{{"code", code}, {"severity", severity}, {"path", path}, {"message", message}, {"hint", hint}};
}

// page._find(frame_id): the frame of that id under the page's first frame (KeyError: none; IndexError: no frames).
const core::Frame* find_first(const core::Frame& node, const std::string& id) {
    if (node.id == id) return &node;
    for (const core::Frame& child : node.children) {
        if (const core::Frame* found = find_first(child, id)) return found;
    }
    return nullptr;
}
const core::Frame* find_frame(const core::Page& page, const std::optional<std::string>& id) {
    if (page.frames.empty() || !id) return nullptr;
    return find_first(page.frames.front(), *id);
}

// The panel's candidates ((frame.panel or {}).get("candidates", [])).
std::vector<Json> candidates_of(const core::Frame& frame) {
    const Json panel = frame.panel && core::py_truthy(*frame.panel) ? *frame.panel : Json::object();
    return core::iterate(core::py_get(panel, "candidates", Json::array()));
}

// preflight._candidate_for
std::optional<Json> candidate_for(const core::Page& page, const core::Layer& layer) {
    const Json source = layer.source && core::py_truthy(*layer.source) ? *layer.source : Json::object();
    const Json* cand_id = core::dict_get(source, "candidate");
    if (cand_id == nullptr || !core::py_truthy(*cand_id) || !layer.frame_id || layer.frame_id->empty()) return std::nullopt;
    const core::Frame* frame = find_frame(page, layer.frame_id);
    if (frame == nullptr) return std::nullopt;
    for (const Json& c : candidates_of(*frame)) {
        const Json* id = core::dict_get(c, "id");
        if (core::py_equals(id != nullptr ? *id : Json(nullptr), *cand_id)) return std::optional<Json>(c);
    }
    return std::nullopt;
}

// (cand or {}).get(key)
Json cand_get(const std::optional<Json>& cand, std::string_view key) {
    if (!cand || !core::py_truthy(*cand)) return nullptr;
    const Json* value = core::dict_get(*cand, key);
    return value != nullptr ? *value : Json(nullptr);
}

// preflight._drawn_origin: where the picture was drawn (an enlargement followed back to the picture it enlarged).
Json drawn_origin(const core::Page& page, const core::Layer& layer, std::optional<Json> cand) {
    Json origin = core::py_or(cand_get(cand, "origin"), Json::object());
    const core::Frame* frame = find_frame(page, layer.frame_id);
    if (frame == nullptr) return origin;
    PyDict pool;
    for (const Json& c : candidates_of(*frame)) {
        const Json* id = core::dict_get(c, "id");
        pool.set(id != nullptr ? *id : Json(nullptr), c);
    }
    for (int step = 0; step < 6; ++step) {
        if (!core::py_truthy(cand_get(cand, "upscaled"))) break;
        const Json* parent = core::dict_get(*cand, "parent");
        if (parent == nullptr || !core::py_truthy(*parent)) break;
        const Json* next = pool.find(*parent);
        if (next == nullptr) break;
        cand = *next;
        origin = core::py_or(core::py_get(*cand, "origin"), Json::object());
    }
    return origin;
}

// Image.open(path).size of an asset picture; nothing when the file is not there.
std::optional<std::pair<std::int64_t, std::int64_t>> image_size(const storage::AssetStore& store, const std::string& ref) {
    const fs::path path = store.path(ref, ".png");
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in) throw core::Error("io", "cannot read " + core::path_to_utf8(path));
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return picture_size(bytes);
}

// TEXT-01 (a line holding its ruby by place; Python's lines are checked as Python checks them): a ruby that needs review
// is an error (the official export stops on it, as the studio's preflight) — said for a line placed nowhere too.
void ruby_review_issues(const core::StoryLine& line, const core::Page& page, const std::string& short_text, const Json& box, Json& out) {
    for (const core::RubySpan& span : *line.ruby_spans) {
        if (span.review.empty()) continue;
        const std::string why = span.review == "unplaced" ? "親文字が本文に見つからない" : span.review == "ambiguous" ? "どの語に付くか決められない"
                                                                                                           : "親文字が書き換えられた";
        out.push_back(issue("error", "ruby_review", page,
                            "台詞「" + short_text + "」のルビ「" + span.ruby + "」（親文字「" + span.base + "」）が要確認（" + why +
                                "）。台詞の欄で振り直すか外す",
                            box, "line", line.id));
    }
}

// fonts@1: why an added face is not drawn in — 「…のファイルがこのパソコンに無いため」, or, when something is where its file
// should be that is not its file (another's content, another size), 「…のファイルが無いか、壊れているため」.
std::string no_file(const core::fonts::Entry& face) {
    return render::font_files::damaged(face.key) ? "のファイルが無いか、壊れているため" : "のファイルがこのパソコンに無いため";
}

// What its lettering could not do as asked (render::text::ruby_notes at the check's 150 dpi): a warning. A lettering
// that cannot be set (what _text_size_mm passes over) says nothing here and stops nothing; what this build does not
// letter yet is said, as text_size_mm says it.
void ruby_note_issues(const core::StoryLine& line, const core::Page& page, const std::string& short_text, const Json& box, Json& out) {
    std::vector<render::text::RubyNote> notes;
    try {
        notes = render::text::ruby_notes(line, 150);
    } catch (const render::NotYetPorted&) {
        throw;
    } catch (const std::exception&) {
        return;
    }
    const auto ruby_of = [&line](std::size_t i) { return i < line.ruby_spans->size() ? (*line.ruby_spans)[i].ruby : std::string(); };
    for (const render::text::RubyNote& note : notes) {
        const std::string reading = "台詞「" + short_text + "」のルビ「" + ruby_of(note.span) + "」";
        std::string message;
        if (note.kind == "overflow") {
            message = reading + "が本文全体より長いため、文字組を広げて描いた（読みを短くするか、ルビの大きさ・字間を変える）";
        } else if (note.kind == "overlap") {
            message = reading + "が隣のルビと重なっている（字間か揃えを変える）";
        } else if (note.kind == "font_fallback" && note.detail.rfind("font:", 0) == 0) {
            // (fonts@1: one of the faces Genko comes with, its file not on this computer, is said by its name, not its key)
            const core::fonts::Entry* face = core::fonts::find(note.detail.substr(5));
            message = face != nullptr && face->added
                          ? reading + "の書体「" + face->label + "」" + no_file(*face) + "、台詞の書体で描いた（アプリを入れ直すと元の書体で描ける）"
                          : reading + "の書体「" + note.detail.substr(5) + "」が見つからないため、台詞の書体で描いた";
        } else if (note.kind == "font_fallback") {
            message = reading + "の字「" + note.detail + "」がルビの書体に無く、別の書体で描いた";
        } else if (note.kind == "glyph_missing") {
            message = reading + "の字「" + note.detail + "」を描いた書体に、その字が無い";
        } else {
            message = reading + "の親文字が描かれない（句点を省いた所など）";
        }
        const std::string code = "ruby_" + note.kind;
        out.push_back(issue("warning", code.c_str(), page, message, box, "line", line.id));
    }
}

// fonts@1 (書体の追加 F2): the faces Genko comes with whose files are not on this computer (render/font_files: not
// installed), wherever this page's letters name them — a line's style, a record's character attributes and its ranges'
// (the book's type styles they follow too), a type layer's record (its rubies' too: a line's rubies are said by
// ruby_font_fallback), the type layers of the smart objects' contents the page shows, and the book's usual face —, each
// said once a page by its name, with what the letters were drawn in instead; and a face whose own file is there but
// whose partner's — the face that draws its kanji — is not, when a letter of those words is one the face itself does
// not have. Only the forty added keys are looked at: a font file that is not there, or a name nobody knows, says what
// it always said (nothing here), so a book of before is told what it was told.
struct LostFace {
    const core::fonts::Entry* face = nullptr;
    bool usual = false;    // (letters that would be the default dialogue face's: drawn in アンチック)
    bool effects = false;  // (a sound effect's own face: drawn in the effects face)
    bool reading = false;  // (a type layer's ruby: drawn in its text's face)
    bool partner = false;  // (the face is there; its partner is not)
    Json box = nullptr;
    const char* kind = "page";
    Json id = nullptr;
};

// Whether a letter of `words` is one an installed added face does not draw itself (its partner's, were it there).
bool needs_partner(const core::fonts::Entry& entry, std::string_view words) {
    try {
        render::text::Fonts fonts;
        const render::text::Face face = render::text::face_of(Json(entry.key));
        if (face.key != entry.key) return false;
        for (const char32_t c : fonts.normalize(face, render::text::u32(words))) {
            if (render::text::py_isspace(c) || c < 0x20 || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xE0100 && c <= 0xE01EF) || c == 0x200D) continue;
            const std::string drawn = fonts.path_for(face, std::u32string_view(&c, 1));
            if (drawn != face.kana && drawn != face.other) return true;
        }
    } catch (const std::exception&) {  // (the face lost this moment: said as not installed at the next look)
    }
    return false;
}

// (how: 0 the default dialogue face's letters, 1 a sound effect's, 2 a ruby's; `words`: the letters the face is asked for)
void note_face(std::vector<LostFace>& lost, const std::string& font, int how, std::string_view words, const Json& box, const char* kind,
               const Json& id) {
    const core::fonts::Entry* face = core::fonts::find(font);
    if (face == nullptr || !face->added) return;
    bool partner = false;
    if (render::font_files::present(face->key)) {
        const core::fonts::Entry* with = face->fallback.empty() ? nullptr : core::fonts::find(face->fallback);
        if (with == nullptr || !with->added || render::font_files::present(with->key)) return;
        const bool said = std::any_of(lost.begin(), lost.end(), [&](const LostFace& l) { return l.face == face && l.partner; });
        if (!said && !needs_partner(*face, words)) return;  // (no letter here is the partner's: nothing was drawn otherwise)
        partner = true;
    }
    auto found = std::find_if(lost.begin(), lost.end(), [&](const LostFace& l) { return l.face == face && l.partner == partner; });
    if (found == lost.end()) {
        lost.push_back(LostFace{face, false, false, false, partner, box, kind, id});
        found = lost.end() - 1;
    }
    (how == 0 ? found->usual : how == 1 ? found->effects : found->reading) = true;
}

// Every string under a key "font" in a record's native_type (its own character attributes, its ranges').
void fonts_under(const Json& value, std::vector<std::string>& out) {
    if (value.is_object()) {
        for (const auto& [key, item] : value.items()) {
            if (key == "font" && item.is_string()) out.push_back(item.get<std::string>());
            else fonts_under(item, out);
        }
    } else if (value.is_array()) {
        for (const Json& item : value) fonts_under(item, out);
    }
}

void note_record(std::vector<LostFace>& lost, const core::StoryLine& record, bool rubies, const Json* styles, const Json& box, const char* kind,
                 const Json& id) {
    if (record.style.is_object()) {
        const auto font = record.style.find("font");
        if (font != record.style.end() && font->is_string()) {
            note_face(lost, font->get<std::string>(), record.balloon == "sfx" ? 1 : 0, record.text, box, kind, id);
        }
    }
    if (record.native_type) {
        std::vector<std::string> named;
        fonts_under(*record.native_type, named);
        // (and the faces its letters take from the book's type styles: what the lettering resolves them to)
        try {
            for (const core::type_text::CharRun& run : core::type_text::resolve_chars(record, styles)) {
                if (!run.attrs.is_object()) continue;
                const auto font = run.attrs.find("font");
                if (font != run.attrs.end() && font->is_string()) named.push_back(font->get<std::string>());
            }
        } catch (const core::Error&) {  // (a record that cannot be resolved is another check's)
        }
        for (const std::string& font : named) note_face(lost, font, 0, record.text, box, kind, id);
    }
    if (rubies && record.ruby_spans) {
        for (const core::RubySpan& span : *record.ruby_spans) {
            if (span.font && span.review.empty()) note_face(lost, *span.font, 2, span.ruby, box, kind, id);
        }
    }
}

// The type layers of the contents a page shows, directly or inside other contents (each contents once).
void note_contents(std::vector<LostFace>& lost, const core::Document& doc, const core::Page& page, const Json* styles, std::set<std::string>& seen) {
    for (const std::string& id : core::smart::shown_on(page)) {
        if (!seen.insert(id).second) continue;
        const auto it = doc.smart_contents.find(id);
        if (it == doc.smart_contents.end() || !it->second || !it->second->page) continue;
        for (const core::Layer& layer : it->second->page->layers) {
            if (layer.type) note_record(lost, *layer.type, true, styles, nullptr, "page", nullptr);
        }
        note_contents(lost, doc, *it->second->page, styles, seen);
    }
}

void lost_face_issues(const std::vector<LostFace>& lost, const core::Page& page, Json& out) {
    for (const LostFace& l : lost) {
        if (l.partner) {
            const core::fonts::Entry* with = core::fonts::find(l.face->fallback);
            out.push_back(issue("warning", "font_partner_not_installed", page,
                                "書体「" + l.face->label + "」の漢字などを受け持つ書体「" + (with != nullptr ? with->label : l.face->fallback) + "」" +
                                    (with != nullptr ? no_file(*with) : std::string("のファイルがこのパソコンに無いため")) +
                                    "、その字はゴシックで描いた（アプリを入れ直すと元の書体で描ける）",
                                l.box, l.kind, l.id));
            continue;
        }
        std::string drawn;
        const std::pair<bool, const char*> instead[] = {{l.usual, "アンチック"}, {l.effects, "極太の書体"}, {l.reading, "本文の書体"}};
        for (const auto& [used, name] : instead) {
            if (used) drawn += (drawn.empty() ? "" : "と") + std::string(name);
        }
        out.push_back(issue("warning", "font_not_installed", page,
                            "書体「" + l.face->label + "」" + no_file(*l.face) + "、代わりに" + drawn + "で描いた（アプリを入れ直すと元の書体で描ける）", l.box,
                            l.kind, l.id));
    }
}

// The book's usual face (font_path), said on the book's first page: its file not on this computer, or — the face
// there — its partner's, when a line that names no face of its own has a letter the partner draws.
void usual_face_issues(const core::Document& episode, const core::Page& page, Json& out) {
    const core::fonts::Entry* usual = core::fonts::find(episode.font_path);
    if (usual == nullptr || !usual->added) return;
    if (!render::font_files::present(usual->key)) {
        out.push_back(issue("warning", "font_not_installed", page,
                            "この本のいつもの書体「" + usual->label + "」" + no_file(*usual) +
                                "、書体を決めていない台詞をアンチックで描いた（アプリを入れ直すと元の書体で描ける）"));
        return;
    }
    const core::fonts::Entry* with = usual->fallback.empty() ? nullptr : core::fonts::find(usual->fallback);
    if (with == nullptr || !with->added || render::font_files::present(with->key)) return;
    for (const core::StoryLine& line : episode.story) {
        const bool own = line.style.is_object() && line.style.contains("font") && line.style["font"].is_string();
        if (own || !needs_partner(*usual, line.text)) continue;
        out.push_back(issue("warning", "font_partner_not_installed", page,
                            "この本のいつもの書体「" + usual->label + "」の漢字などを受け持つ書体「" + with->label + "」" + no_file(*with) +
                                "、その字はゴシックで描いた（アプリを入れ直すと元の書体で描ける）"));
        return;
    }
}

// fukidashi@2 (SPEC BALLOON-02): the tone inside a line's balloon (style.fill_tone) on a monochrome page, at the page's
// own resolution — too light where its dots (its stripes) would be under two pixels, which drop out when the page is
// made black and white; too dark where the white left between them would be. A tone that grows from one density to
// another is judged at both its ends (one that begins at nothing passes through dots of every small size).
void tone_print_issues(const core::StoryLine& line, const core::Page& page, const std::string& short_text, const Json& box, Json& out) {
    if (!line.style.is_object()) return;
    const auto tone = line.style.find("fill_tone");
    if (tone == line.style.end() || !tone->is_object()) return;
    const auto number = [&](const char* key, double fallback, double least, double most) {
        const auto found = tone->find(key);
        if (found == tone->end() || !found->is_number()) return fallback;
        return core::py_max(least, core::py_min(most, core::to_float(*found)));
    };
    const double density = number("density", 0.0, 0.0, 0.9);
    const bool graded = tone->contains("to") && (*tone)["to"].is_number();
    const double to = graded ? number("to", density, 0.0, 0.9) : density;
    const double lightest = core::py_min(density, to), darkest = core::py_max(density, to);
    if (!(darkest > 0)) return;  // (nothing is drawn)
    const bool stripes = tone->contains("pattern") && (*tone)["pattern"] == Json("line");
    const double dpi = page.spec.dpi.value() > 0 ? page.spec.dpi.value() : 600.0;
    const render::text::balloon::TonePrint safe = render::text::balloon::tone_print_range(dpi, number("lpi", 60.0, 20.0, 85.0), stripes);
    const auto percent = [](double share, bool up) { return std::to_string(static_cast<int>(up ? std::ceil(share * 100 - 1e-9) : std::floor(share * 100 + 1e-9))); };
    const std::string what = stripes ? "線" : "点";
    if (lightest < safe.lightest - 1e-12 && (lightest > 0 || graded)) {
        out.push_back(issue("warning", "balloon_tone_light", page,
                            "台詞「" + short_text + "」のフキダシの中のトーンが薄すぎる（" + what + "が 2 画素より細くなり、白黒の印刷で飛ぶ。この線数なら" +
                                (graded ? "薄い側の濃さを " : "濃さを ") + percent(safe.lightest, true) + "% 以上にする）",
                            box, "line", line.id));
    }
    if (darkest > safe.darkest + 1e-12) {
        out.push_back(issue("warning", "balloon_tone_dark", page,
                            "台詞「" + short_text + "」のフキダシの中のトーンが濃すぎる（" + what + "のあいだの白が 2 画素より細くなり、白黒の印刷でつぶれる。この線数なら" +
                                (graded ? "濃い側の濃さを " : "濃さを ") + percent(safe.darkest, false) + "% 以下にする）",
                            box, "line", line.id));
    }
}

struct ReportedFace {
    std::string who;
    std::string frame_id;
    std::array<double, 4> core{};
};

std::vector<ReportedFace> collect_reported_faces(const core::Page& page) {
    std::vector<ReportedFace> out;
    for (const core::Frame* frame : page.leaf_frames()) {
        if (!frame->panel || !core::py_truthy(*frame->panel)) continue;
        const Json& panel = *frame->panel;
        if (regions_stale(panel)) continue;
        const Json* regions = core::dict_get(panel, "regions");
        if (regions == nullptr || !regions->is_array()) continue;
        const core::Rect clip = core::clip_box(page, frame, frame->bleed ? "bleed" : "frame");
        const double cx0 = clip.x.value(), cy0 = clip.y.value();
        const double cx1 = cx0 + clip.width.value(), cy1 = cy0 + clip.height.value();
        for (const Json& r : *regions) {
            const Json* rkind = core::dict_get(r, "kind");
            const Json* rect = core::dict_get(r, "rect_mm");
            if (rkind == nullptr || !core::is_one_of(*rkind, {"face", "head"}) || rect == nullptr || !rect->is_array() || rect->size() != 4) continue;
            const std::vector<double> v = core::unpack_floats(*rect, 4);
            if (!(v[2] > 0.0) || !(v[3] > 0.0)) continue;
            const double fx0 = std::max(cx0, v[0] + v[2] * 0.15);
            const double fy0 = std::max(cy0, v[1] + v[3] * 0.30);
            const double fx1 = std::min(cx1, v[0] + v[2] * 0.85);
            const double fy1 = std::min(cy1, v[1] + v[3] * 0.92);
            if (fx1 <= fx0 + 0.5 || fy1 <= fy0 + 0.5) continue;
            out.push_back(ReportedFace{str_or(core::dict_get(r, "char"), ""), frame->id, {fx0, fy0, fx1 - fx0, fy1 - fy0}});
        }
    }
    return out;
}

bool point_in_balloon_body(const core::StoryLine& line, std::string_view kind, const std::array<double, 4>& bbody, double px, double py) {
    (void)line;
    const double bx = bbody[0], by = bbody[1], bw = bbody[2], bh = bbody[3];
    if (!(bw > 0.0) || !(bh > 0.0)) return false;
    if (px < bx || px > bx + bw || py < by || py > by + bh) return false;
    if (kind == "speech" || kind == "thought" || kind == "whisper" || kind == "cloud" || kind == "shout" || kind == "electric") {
        const double nx = (px - (bx + bw * 0.5)) / (bw * 0.5);
        const double ny = (py - (by + bh * 0.5)) / (bh * 0.5);
        return nx * nx + ny * ny <= 1.0;
    }
    if (kind == "diamond") {
        const double nx = std::fabs(px - (bx + bw * 0.5)) / (bw * 0.5);
        const double ny = std::fabs(py - (by + bh * 0.5)) / (bh * 0.5);
        return nx + ny <= 1.0;
    }
    return true;
}

double balloon_face_cover_share(const core::StoryLine& line, std::string_view kind, const std::array<double, 4>& bbody,
                                const std::array<double, 4>& fcore) {
    if (overlap(bbody, fcore) <= 0.0) return 0.0;
    constexpr int kGrid = 8;
    int hit = 0;
    for (int gy = 0; gy < kGrid; ++gy) {
        const double py = fcore[1] + fcore[3] * (static_cast<double>(gy) + 0.5) / static_cast<double>(kGrid);
        for (int gx = 0; gx < kGrid; ++gx) {
            const double px = fcore[0] + fcore[2] * (static_cast<double>(gx) + 0.5) / static_cast<double>(kGrid);
            if (point_in_balloon_body(line, kind, bbody, px, py)) ++hit;
        }
    }
    return static_cast<double>(hit) / static_cast<double>(kGrid * kGrid);
}

bool segment_intersects_rect(double x0, double y0, double x1, double y1, const std::array<double, 4>& r) {
    const double rx0 = r[0], ry0 = r[1], rx1 = r[2], ry1 = r[3];
    auto inside = [&](double x, double y) { return rx0 <= x && x <= rx1 && ry0 <= y && y <= ry1; };
    if (inside(x0, y0) || inside(x1, y1)) return true;
    auto seg_hit = [](double ax, double ay, double bx, double by, double cx, double cy, double dx, double dy) {
        auto cross = [](double ux, double uy, double vx, double vy) { return ux * vy - uy * vx; };
        const double d1 = cross(dx - cx, dy - cy, ax - cx, ay - cy);
        const double d2 = cross(dx - cx, dy - cy, bx - cx, by - cy);
        const double d3 = cross(bx - ax, by - ay, cx - ax, cy - ay);
        const double d4 = cross(bx - ax, by - ay, dx - ax, dy - ay);
        return ((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0));
    };
    return seg_hit(x0, y0, x1, y1, rx0, ry0, rx1, ry0) || seg_hit(x0, y0, x1, y1, rx1, ry0, rx1, ry1) ||
           seg_hit(x0, y0, x1, y1, rx1, ry1, rx0, ry1) || seg_hit(x0, y0, x1, y1, rx0, ry1, rx0, ry0);
}

bool point_in_triangle(double px, double py, double ax, double ay, double bx, double by, double cx, double cy) {
    const double d1 = (px - bx) * (ay - by) - (ax - bx) * (py - by);
    const double d2 = (px - cx) * (by - cy) - (bx - cx) * (py - cy);
    const double d3 = (px - ax) * (cy - ay) - (cx - ax) * (py - ay);
    const bool has_neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    const bool has_pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(has_neg && has_pos);
}

bool triangle_intersects_rect(double ax, double ay, double bx, double by, double cx, double cy, const std::array<double, 4>& r) {
    if (point_in_triangle(r[0], r[1], ax, ay, bx, by, cx, cy) || point_in_triangle(r[2], r[1], ax, ay, bx, by, cx, cy) ||
        point_in_triangle(r[0], r[3], ax, ay, bx, by, cx, cy) || point_in_triangle(r[2], r[3], ax, ay, bx, by, cx, cy)) {
        return true;
    }
    return segment_intersects_rect(ax, ay, bx, by, r) || segment_intersects_rect(bx, by, cx, cy, r) || segment_intersects_rect(cx, cy, ax, ay, r);
}

}  // namespace

Json page_issues(const core::Document& episode, const core::Page& page) {
    Json out = Json::array();
    const core::Rect t = page.trim_rect_mm();
    const std::array<double, 4> trim{t.x.value(), t.y.value(), t.width.value(), t.height.value()};
    const core::Rect inner = page.inner_rect_mm(episode.start_side ? std::string_view(*episode.start_side) : std::string_view());
    const double ix = inner.x.value(), iy = inner.y.value(), iw = inner.width.value(), ih = inner.height.value();
    const std::vector<const core::StoryLine*> lines = episode.story_for_page(page.index);
    std::vector<std::pair<const core::StoryLine*, std::array<double, 4>>> placed;
    std::vector<LostFace> lost;  // (fonts@1: the faces this page names that are not installed, in the order met)
    const Json* styles = episode.type_styles ? &*episode.type_styles : nullptr;
    std::vector<Json> toned_groups;  // (fukidashi@2: the joined groups whose tone has been looked at — a group's is its first line's)
    const std::vector<ReportedFace> reported_faces = collect_reported_faces(page);
    for (const core::StoryLine* line : lines) {
        std::string text = line->text;
        std::erase(text, '\n');
        const std::string short_text = head(text, 14) + (chars(text).size() > 14 ? "…" : "");
        if (!line->x_mm.truthy() && !line->y_mm.truthy() && line->balloon.empty()) {
            out.push_back(issue("error", "line_unplaced", page, "台詞「" + short_text + "」がどこにも置かれていない", nullptr, "line", line->id));
            if (line->ruby_spans) ruby_review_issues(*line, page, short_text, nullptr, out);  // (TEXT-01: said wherever the line is)
            continue;
        }
        // (the box of the line's words: an oval's letters have their own inside its balloon's — fukidashi@1, SPEC BALLOON-01:
        // for an oval of a book of before, the box it had there, so the book is told what it was told)
        const std::array<double, 4> letters = core::letter_box(*line);
        const std::array<double, 4> box{letters[0], letters[1], line->w_mm.truthy() ? letters[2] : 0.0, line->h_mm.truthy() ? letters[3] : 0.0};
        placed.emplace_back(line, box);
        const auto [x, y, w, h] = box;
        const std::string kind = line->balloon.empty() ? std::string("speech") : line->balloon;
        if (x < trim[0] - 0.01 || y < trim[1] - 0.01 || x + w > trim[0] + trim[2] + 0.01 || y + h > trim[1] + trim[3] + 0.01) {
            out.push_back(issue("error", "text_outside_trim", page, "台詞「" + short_text + "」が仕上がり線の外にはみ出している（裁ち落とされる）",
                                box_json(std::vector<double>(box.begin(), box.end())), "line", line->id));
        } else if (kind != "sfx" && (x < ix - 0.5 || y < iy - 0.5 || x + w > ix + iw + 0.5 || y + h > iy + ih + 0.5)) {
            out.push_back(issue("warning", "text_outside_frame", page, "台詞「" + short_text + "」が基本枠の外にある（裁ちずれで切れるおそれ）",
                                box_json(std::vector<double>(box.begin(), box.end())), "line", line->id));
        }
        if (kind != "sfx" && kind != "none" && !text.empty()) {
            const auto size = text_size_mm(*line);
            if (size && *size < kMinTextMm) {
                out.push_back(issue("warning", "text_too_small", page,
                                    "台詞「" + short_text + "」の文字が " + fixed(*size, 1) + " mm まで小さくなっている（フキダシを大きくするか、文を短く）",
                                    box_json(std::vector<double>(box.begin(), box.end())), "line", line->id));
            }
        }
        // P0-A1 (1): Balloon covering reported character face_core.
        const std::array<double, 4> bbody = core::body_box(*line);
        if (kind != "sfx" && kind != "none" && bbody[2] > 0.0 && bbody[3] > 0.0) {
            for (const ReportedFace& rf : reported_faces) {
                if (line->frame_id && !line->frame_id->empty() && *line->frame_id != rf.frame_id) continue;
                const double share = balloon_face_cover_share(*line, kind, bbody, rf.core);
                if (share >= 0.20) {
                    const int pct = static_cast<int>(std::lround(share * 100.0));
                    const std::string who_label = rf.who.empty() ? std::string("キャラクター") : rf.who;
                    out.push_back(issue("warning", "balloon_covers_face", page,
                                        "台詞「" + short_text + "」のフキダシが" + who_label + "の顔に被っている（" + std::to_string(pct) +
                                            "%）。move_line で顔を避ける",
                                        box_json(std::vector<double>(bbody.begin(), bbody.end())), "line", line->id));
                    break;
                }
            }
        }
        // P0-A1 (2): 1-char orphan wrap, balloon contour text overflow, and rendered glyph strips (in mm) for inward-tail collision.
        std::vector<std::array<double, 4>> ink_mm;
        const bool check_typeset_fit =
            episode.strict_gates || core::py_truthy(episode.studio) || (line->frame_id && !line->frame_id->empty());
        if (check_typeset_fit && kind != "sfx" && kind != "picture" && !text.empty() && render::text::shape_of(*line).empty() &&
            !(line->path && !line->path->empty())) {
            try {
                constexpr int kCheckDpi = 150;
                const render::text::SetLayout sl =
                    render::text::set_layout(*line, kCheckDpi, std::nullopt, render::text::LetterParts{false, true, false, false});
                if (sl.set.effects.empty() || std::find(sl.set.effects.begin(), sl.set.effects.end(), "text_path") == sl.set.effects.end()) {
                    std::size_t explicit_nonempty = 0;
                    std::size_t explicit_single = 0;
                    std::size_t seg_start = 0;
                    while (seg_start <= line->text.size()) {
                        const std::size_t nl = line->text.find('\n', seg_start);
                        const std::string seg = nl == std::string::npos ? line->text.substr(seg_start) : line->text.substr(seg_start, nl - seg_start);
                        if (!seg.empty()) {
                            ++explicit_nonempty;
                            if (chars(seg).size() == 1) ++explicit_single;
                        }
                        if (nl == std::string::npos) break;
                        seg_start = nl + 1;
                    }
                    std::size_t rendered_single = 0;
                    for (const render::text::SetRow& row : sl.set.rows) {
                        if (row.chars.size() == 1) ++rendered_single;
                    }
                    const bool studio_or_explicit = episode.strict_gates || core::py_truthy(episode.studio) ||
                                                    line->text.find('\n') != std::string::npos ||
                                                    (line->style.is_object() && line->style.contains("size_mm"));
                    if (studio_or_explicit && explicit_nonempty > 0 && sl.set.rows.size() > explicit_nonempty && rendered_single > explicit_single) {
                        out.push_back(issue("warning", "text_orphan_wrap", page,
                                            "台詞「" + short_text +
                                                "」がフキダシ内で1文字だけ折り返されている（泣き別れ）。edit_line の auto_fit: true または改行位置を調整する",
                                            box_json(std::vector<double>(box.begin(), box.end())), "line", line->id));
                    }
                    if (!sl.layout.image.empty() && sl.layout.em > 0) {
                        const render::Point at = render::text::lettering_at(*line, kCheckDpi, sl.layout.corner_x, sl.layout.corner_y);
                        const auto strips = render::text::ink_rects(sl.layout.image, sl.layout.em);
                        const double to_mm = 25.4 / static_cast<double>(kCheckDpi);
                        ink_mm.reserve(strips.size());
                        bool overflowed = false;
                        double min_clear_mm = 1e9;
                        const double em_mm = static_cast<double>(sl.layout.em) * to_mm;
                        const double border_half_mm =
                            0.5 * std::max(0.0, (line->style.is_object() && line->style.contains("border_mm") && line->style["border_mm"].is_number())
                                                    ? core::to_float(line->style["border_mm"])
                                                    : 0.35);
                        const double bcx = bbody[0] + bbody[2] * 0.5;
                        const double bcy = bbody[1] + bbody[3] * 0.5;
                        const double ba = bbody[2] * 0.5;
                        const double bb = bbody[3] * 0.5;
                        for (const auto& s : strips) {
                            const double x0m = (static_cast<double>(at.x) + static_cast<double>(s[0])) * to_mm;
                            const double y0m = (static_cast<double>(at.y) + static_cast<double>(s[1])) * to_mm;
                            const double x1m = (static_cast<double>(at.x) + static_cast<double>(s[2])) * to_mm;
                            const double y1m = (static_cast<double>(at.y) + static_cast<double>(s[3])) * to_mm;
                            ink_mm.push_back({x0m, y0m, x1m, y1m});
                            if (kind != "none" && kind != "aside" && ba > 0.5 && bb > 0.5) {
                                const std::array<std::array<double, 2>, 4> corners{{{x0m, y0m}, {x1m, y0m}, {x0m, y1m}, {x1m, y1m}}};
                                for (const auto& c : corners) {
                                    if (core::is_oval(*line)) {
                                        const double nx = (c[0] - bcx) / ba;
                                        const double ny = (c[1] - bcy) / bb;
                                        const double r2 = nx * nx + ny * ny;
                                        if (r2 > 1.06 * 1.06) overflowed = true;
                                        const double r = std::sqrt(r2);
                                        if (r > 1e-6) {
                                            const double dist_c = std::hypot(c[0] - bcx, c[1] - bcy);
                                            const double clear = dist_c * (1.0 / r - 1.0) - border_half_mm;
                                            min_clear_mm = std::min(min_clear_mm, clear);
                                        }
                                    } else if (kind == "diamond") {
                                        const double nx = std::fabs(c[0] - bcx) / ba;
                                        const double ny = std::fabs(c[1] - bcy) / bb;
                                        const double r = nx + ny;
                                        if (r > 1.06) overflowed = true;
                                        if (r > 1e-6) {
                                            const double dist_c = std::hypot(c[0] - bcx, c[1] - bcy);
                                            min_clear_mm = std::min(min_clear_mm, dist_c * (1.0 / r - 1.0) - border_half_mm);
                                        }
                                    } else {
                                        if (c[0] < bbody[0] - 0.35 || c[0] > bbody[0] + bbody[2] + 0.35 || c[1] < bbody[1] - 0.35 ||
                                            c[1] > bbody[1] + bbody[3] + 0.35) {
                                            overflowed = true;
                                        }
                                        const double d_rect = std::min({c[0] - bbody[0], (bbody[0] + bbody[2]) - c[0], c[1] - bbody[1],
                                                                        (bbody[1] + bbody[3]) - c[1]}) -
                                                              border_half_mm;
                                        min_clear_mm = std::min(min_clear_mm, d_rect);
                                    }
                                }
                            }
                        }
                        if (overflowed) {
                            out.push_back(issue("warning", "balloon_text_overflow", page,
                                                "台詞「" + short_text +
                                                    "」の文字がフキダシの枠線からはみ出している。edit_line の auto_fit: true または move_line でフキダシを広げる",
                                                box_json(std::vector<double>(bbody.begin(), bbody.end())), "line", line->id));
                        } else {
                            const bool check_tight_pad =
                                (core::is_oval(*line) || kind == "rounded" || kind == "dotted_box" || kind == "tone_box" || kind == "fancy_box" ||
                                 kind == "capsule" || kind == "polygon") &&
                                (core::py_truthy(episode.studio) || (line->style.is_object() && line->style.contains("padding_em")));
                            const double min_want_mm = std::max(1.05, em_mm * 0.25);
                            if (check_tight_pad && min_clear_mm < min_want_mm) {
                                const int tenths = std::max(0, static_cast<int>(std::round(std::max(0.0, min_clear_mm) * 10.0)));
                                const std::string gap_str = std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
                                out.push_back(issue("warning", "balloon_padding_tight", page,
                                                    "台詞「" + short_text + "」の文字とフキダシ枠線が近すぎる（残り余白 約" + gap_str +
                                                        "mm）。auto_fit: true で再採寸するか文字サイズ・内余白を調整する",
                                                    box_json(std::vector<double>(bbody.begin(), bbody.end())), "line", line->id));
                            }
                        }
                    }
                }
            } catch (const render::NotYetPorted&) {
                throw;
            } catch (const std::exception&) {
            }
        }
        std::vector<Json> tails = line->tails;
        if (tails.empty() && line->tail) tails.push_back(Json{{"to", Json::array({line->tail->x.json(), line->tail->y.json()})}});
        for (const Json& tail : tails) {
            const Json* to = core::dict_get(tail, "to");
            const Json* tail_kind = core::dict_get(tail, "kind");
            if (tail_kind != nullptr && *tail_kind == Json("inward")) {
                // P0-A1 (3): Check whether inward notch triangle slices into rendered glyph ink.
                if (to != nullptr && to->is_array() && to->size() >= 2 && !ink_mm.empty() && bbody[2] > 0.0 && bbody[3] > 0.0) {
                    const double tx = core::to_float((*to)[0]);
                    const double ty = core::to_float((*to)[1]);
                    const double bcx = bbody[0] + bbody[2] * 0.5;
                    const double bcy = bbody[1] + bbody[3] * 0.5;
                    const Json* via = core::dict_get(tail, "via");
                    double dir_x = tx - bcx;
                    double dir_y = ty - bcy;
                    if (via != nullptr && via->is_array() && via->size() >= 2) {
                        dir_x = core::to_float((*via)[0]) - tx;
                        dir_y = core::to_float((*via)[1]) - ty;
                    } else {
                        // Nearest point on ellipse/rect boundary from tip outward.
                        const double dx_l = tx - bbody[0], dx_r = (bbody[0] + bbody[2]) - tx;
                        const double dy_t = ty - bbody[1], dy_b = (bbody[1] + bbody[3]) - ty;
                        const double m = std::min({std::fabs(dx_l), std::fabs(dx_r), std::fabs(dy_t), std::fabs(dy_b)});
                        if (m == std::fabs(dx_l)) {
                            dir_x = -1.0;
                            dir_y = 0.0;
                        } else if (m == std::fabs(dx_r)) {
                            dir_x = 1.0;
                            dir_y = 0.0;
                        } else if (m == std::fabs(dy_t)) {
                            dir_x = 0.0;
                            dir_y = -1.0;
                        } else {
                            dir_x = 0.0;
                            dir_y = 1.0;
                        }
                    }
                    const double dlen = std::hypot(dir_x, dir_y);
                    if (dlen > 1e-6) {
                        const double ux = dir_x / dlen, uy = dir_y / dlen;
                        // Ray from tip (tx, ty) along (ux, uy) out to body_box edge.
                        double reach = 0.0;
                        for (int step = 1; step <= 80; ++step) {
                            const double dist = static_cast<double>(step) * 0.5;
                            const double rx = tx + ux * dist, ry = ty + uy * dist;
                            if (!point_in_balloon_body(*line, kind, bbody, rx, ry)) {
                                reach = dist;
                                break;
                            }
                            reach = dist;
                        }
                        const double bx_edge = tx + ux * reach;
                        const double by_edge = ty + uy * reach;
                        const Json* w_json = core::dict_get(tail, "width_mm");
                        const double half_w = 0.5 * (w_json != nullptr && w_json->is_number() ? core::to_float(*w_json) : 3.2);
                        const double px_n = -uy * half_w, py_n = ux * half_w;
                        const double ax = bx_edge + px_n, ay = by_edge + py_n;
                        const double bx2 = bx_edge - px_n, by2 = by_edge - py_n;
                        bool hit_glyph = false;
                        for (const auto& strip : ink_mm) {
                            const std::array<double, 4> padded{strip[0] - 0.15, strip[1] - 0.15, strip[2] + 0.15, strip[3] + 0.15};
                            if (triangle_intersects_rect(ax, ay, bx2, by2, tx, ty, padded)) {
                                hit_glyph = true;
                                break;
                            }
                        }
                        if (hit_glyph) {
                            out.push_back(issue("warning", "inward_tail_hits_text", page,
                                                "台詞「" + short_text +
                                                    "」の内向きツノ（inward）が文字に重なっている。フキダシを広げるかツノの先端位置をずらす",
                                                box_json(std::vector<double>(bbody.begin(), bbody.end())), "line", line->id));
                        }
                    }
                }
                continue;
            }
            if (to != nullptr && core::py_truthy(*to) && core::tail_hidden(*line, *to)) {
                out.push_back(issue("warning", "tail_hidden", page,
                                    "台詞「" + short_text + "」の尾がフキダシの中に埋もれている（誰の台詞か分からない）。move_line の tail で先を外に出す",
                                    box_json(std::vector<double>(box.begin(), box.end())), "line", line->id));
            } else if (to != nullptr && to->is_array() && to->size() >= 2) {
                // P0-A1 (4): Check whether outward tail tip stabs directly into a character's face_core.
                const double tx = core::to_float((*to)[0]);
                const double ty = core::to_float((*to)[1]);
                for (const ReportedFace& rf : reported_faces) {
                    const double inset = 0.5;
                    if (rf.core[2] > 2 * inset && rf.core[3] > 2 * inset && tx >= rf.core[0] + inset && tx <= rf.core[0] + rf.core[2] - inset &&
                        ty >= rf.core[1] + inset && ty <= rf.core[1] + rf.core[3] - inset) {
                        const std::string who_label = rf.who.empty() ? std::string("キャラクター") : rf.who;
                        out.push_back(issue("warning", "tail_hits_face", page,
                                            "台詞「" + short_text + "」のシッポ先端が" + who_label + "の顔の中に刺さっている。顔の手前で止める",
                                            box_json(std::vector<double>(bbody.begin(), bbody.end())), "line", line->id));
                        break;
                    }
                }
            }
        }
        {  // (fukidashi@2, SPEC BALLOON-02: a tone inside the balloon that will not print on a monochrome page)
            bool first_of_group = true;
            if (line->style.is_object()) {
                if (const auto group = line->style.find("group"); group != line->style.end() && core::py_truthy(*group)) {
                    first_of_group = std::find(toned_groups.begin(), toned_groups.end(), *group) == toned_groups.end();
                    if (first_of_group) toned_groups.push_back(*group);
                }
            }
            if (first_of_group && page.spec.expression != "color" && kind != "sfx" && kind != "none" && kind != "picture") {
                tone_print_issues(*line, page, short_text, box_json(std::vector<double>(box.begin(), box.end())), out);
            }
        }
        if (line->ruby_spans) {
            ruby_review_issues(*line, page, short_text, box_json(std::vector<double>(box.begin(), box.end())), out);
            ruby_note_issues(*line, page, short_text, box_json(std::vector<double>(box.begin(), box.end())), out);
        }
        note_record(lost, *line, false, styles, box_json(std::vector<double>(box.begin(), box.end())), "line", line->id);  // (fonts@1)
    }
    // fonts@1: the type layers' records (the page's, and those of the contents its smart objects show), and — said on the
    // book's first page, once a book — the book's usual face
    for (const core::Layer& layer : page.layers) {
        if (layer.type) note_record(lost, *layer.type, true, styles, nullptr, "layer", layer.id);
    }
    if (!episode.smart_contents.empty()) {
        std::set<std::string> seen;
        note_contents(lost, episode, page, styles, seen);
    }
    lost_face_issues(lost, page, out);
    if (!episode.pages.empty() && episode.pages.front()->index.json() == page.index.json()) usual_face_issues(episode, page, out);
    cut_faces(page, out);
    for (std::size_t i = 0; i < placed.size(); ++i) {
        const auto& [a, box_a] = placed[i];
        for (std::size_t j = i + 1; j < placed.size(); ++j) {
            const auto& [b, box_b] = placed[j];
            const Json* group_a = core::dict_get(a->style, "group");
            const Json* group_b = core::dict_get(b->style, "group");
            if (group_a != nullptr && core::py_truthy(*group_a) && core::py_equals(*group_a, group_b != nullptr ? *group_b : Json(nullptr))) continue;
            const double shared = overlap(box_a, box_b);
            double smaller = core::py_min(box_a[2] * box_a[3], box_b[2] * box_b[3]);
            if (smaller == 0.0) smaller = 1.0;  // (`or 1`)
            if (shared / smaller > 0.15) {
                const double x0 = core::py_max(box_a[0], box_b[0]), y0 = core::py_max(box_a[1], box_b[1]);
                const double x1 = core::py_min(box_a[0] + box_a[2], box_b[0] + box_b[2]);
                const double y1 = core::py_min(box_a[1] + box_a[3], box_b[1] + box_b[3]);
                out.push_back(issue("warning", "text_overlap", page, "台詞「" + head(a->text, 8) + "」と「" + head(b->text, 8) + "」が重なっている",
                                    box_json(std::vector<double>{x0, y0, x1 - x0, y1 - y0}), "line", a->id));
            }
        }
    }
    for (const core::Layer& layer : page.layers) {
        if (!layer.visible || !prints(layer)) continue;
        std::string label = layer.title;
        if (label.empty()) {
            label = layer.role == LayerRole::Ink ? "ペン入れ" : layer.role == LayerRole::Bg ? "背景" : layer.role == LayerRole::Tone ? "トーン" : "レイヤー";
        }
        for (const core::Patch& patch : layer.patches) {
            const Json* mode = core::get(patch.attrs, "mode");
            if (mode == nullptr || !mode->is_string() || mode->get_ref<const std::string&>() != "image" || !patch.png || patch.png->empty()) continue;
            const std::int64_t px_w = picture_size(*patch.png).first;
            const double w_mm = core::to_float(core::subscript(core::subscript(patch.attrs, "box"), 2));
            const double dpi = w_mm != 0.0 ? static_cast<double>(px_w) / (w_mm / 25.4) : 0.0;
            if (dpi < kMinDpi) {
                out.push_back(issue("warning", "low_dpi", page,
                                    "「" + label + "」に貼った画像の解像度が " + fixed(dpi, 0) + " dpi（" + std::to_string(kMinDpi) + " 未満。印刷で粗くなる）",
                                    box_json(core::subscript(patch.attrs, "box")), "layer", layer.id));
            }
        }
        if (layer.kind == LayerKind::Raster && has_pixels(layer) && render::selection::kWorkingDpi < kMinDpi) {
            out.push_back(issue("warning", "paint_dpi", page,
                                "ペイントのレイヤー「" + label + "」は " + std::to_string(render::selection::kWorkingDpi) +
                                    " dpi で持っている（細い線はペンのレイヤーで描くと 600 dpi でもきれい）",
                                nullptr, "layer", layer.id));
        }
        // lines and fills beyond the page's edge are cut off
        std::vector<double> xs, ys;
        if (layer.strokes) {
            for (const core::StrokePtr& stroke : layer.strokes->items) {
                for (const core::PointF& p : stroke->points) {
                    xs.push_back(p.x);
                    ys.push_back(p.y);
                }
            }
        }
        for (const core::Patch& patch : layer.patches) {
            const std::vector<double> v = core::unpack_floats(core::subscript(patch.attrs, "box"), 4);
            xs.push_back(v[0]);
            xs.push_back(v[0] + v[2]);
            ys.push_back(v[1]);
            ys.push_back(v[1] + v[3]);
        }
        const core::Rect b = page.bleed_rect_mm();
        if (!xs.empty()) {
            const double x0 = py_min_of(xs), y0 = py_min_of(ys), x1 = py_max_of(xs), y1 = py_max_of(ys);
            if (x0 < b.x.value() - 1 || y0 < b.y.value() - 1 || x1 > b.x.value() + b.width.value() + 1 || y1 > b.y.value() + b.height.value() + 1) {
                out.push_back(issue("warning", "art_outside_page", page, "「" + label + "」の絵が裁ち落としの外まで出ている（はみ出た所は印刷されない）",
                                    box_json(std::vector<double>{x0, y0, x1 - x0, y1 - y0}), "layer", layer.id));
            }
        }
    }
    for (const core::Frame* frame : page.leaf_frames()) {
        if (frame->panel && core::py_truthy(*frame->panel) && regions_stale(*frame->panel)) {
            out.push_back(issue("warning", "regions_stale", page,
                                num(page.index) + " ページのコマ " + str_or(core::dict_get(*frame->panel, "slot"), frame->id) +
                                    " の顔の位置は、差し替える前の絵のもの（report_regions で送り直し、仕上げをやり直す）",
                                nullptr, "frame", frame->id));
        }
    }
    moire(page, out);
    if (page.spread_with && page.spread_with->truthy()) {
        const core::Page* partner = nullptr;
        for (const auto& p : episode.pages) {
            if (p->index == *page.spread_with) {
                partner = p.get();
                break;
            }
        }
        const std::optional<std::string> problem =
            partner != nullptr ? core::facing_problem(episode, page, *partner) : std::optional<std::string>("the partner page is missing");
        if (problem && !problem->empty()) {
            out.push_back(issue("error", "spread_not_facing", page,
                                num(page.index) + " ページの見開きの相手（" + num(*page.spread_with) + " ページ）が向かい合わない"));
        }
    }
    bool art = false;
    std::vector<const core::Layer*> hidden;
    for (const core::Layer& layer : page.layers) {
        const bool drawn = layer.stroke_count() > 0 || !layer.patches.empty() || (layer.shapes && !layer.shapes->items.empty()) || has_pixels(layer);
        if (prints(layer) && (drawn || layer.kind == LayerKind::Placed || layer.kind == LayerKind::Smart)) art = true;
        if (drawn && !prints(layer)) hidden.push_back(&layer);
    }
    if (!art && !hidden.empty()) {
        std::vector<std::string> names;
        for (const core::Layer* layer : hidden) {
            const std::string name = layer->role == LayerRole::Name    ? std::string("ネーム")
                                     : layer->role == LayerRole::Draft ? std::string("下描き")
                                     : layer->title.empty()            ? std::string("レイヤー")
                                                                       : layer->title;
            if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
        }
        std::string joined;
        for (const std::string& name : names) joined += (joined.empty() ? "" : "・") + name;
        out.push_back(issue("error", "art_not_printed", page,
                            num(page.index) + " ページの絵は「" + joined +
                                "」のレイヤーにだけ描かれていて、印刷・書き出しに出ない（ペン入れのレイヤーに描くか、レイヤーの「下描き（書き出さない）」を外す）",
                            nullptr, "layer", hidden.front()->id));
    } else if (!art && lines.empty() && !core::py_truthy(page.effects)) {
        out.push_back(issue("warning", "empty_page", page, num(page.index) + " ページに何も描かれていない"));
    }
    return out;
}

Json studio_check(const core::Document& episode, const fs::path& project, const StudioCheck& options) {
    const storage::AssetStore store(project);
    Json errors = Json::array();
    Json warnings = Json::array();
    Json dpi_table = Json::array();
    const bool studio_project = episode.strict_gates || core::py_truthy(episode.studio);
    PyDict characters;
    for (const Json& c : core::iterate(episode.bible.characters)) {
        const Json* id = core::dict_get(c, "id");
        characters.set(id != nullptr ? *id : Json(nullptr), c);
    }
    std::vector<Json> needed_sheets;  // (a set: each id once, as Python's equality has it)
    for (const auto& page_ptr : episode.pages) {
        const core::Page& page = *page_ptr;
        const std::string where = "/pages/" + num(page.index);
        if (studio_project) {
            if (!page.name_ok) errors.push_back(pf_issue("name_not_approved", "error", where, num(page.index) + " ページのネームが承認されていない"));
            if (!page.art_ok) errors.push_back(pf_issue("art_not_approved", "error", where, num(page.index) + " ページの作画が承認されていない"));
        }
        if (page.stage != "finish") {
            errors.push_back(pf_issue("page_not_finished", "error", where, num(page.index) + " ページが仕上げ（finish）に進んでいない"));
        }
        for (const core::Frame* frame : page.leaf_frames()) {
            if (!frame->panel || frame->panel->is_null()) continue;
            const Json& panel = *frame->panel;
            for (const Json& c : core::iterate(core::py_get(panel, "characters", Json::array()))) {
                if (!c.is_object()) continue;
                const Json* id = core::dict_get(c, "id");
                const Json key = id != nullptr ? *id : Json(nullptr);
                if (characters.find(key) == nullptr) continue;
                const Json value = core::subscript(c, "id");
                if (std::none_of(needed_sheets.begin(), needed_sheets.end(), [&](const Json& s) { return core::py_equals(s, value); })) {
                    needed_sheets.push_back(value);
                }
            }
            const Json* status = core::dict_get(panel, "status");
            if (status == nullptr || !core::is_one_of(*status, {"adopted", "skip"})) {
                errors.push_back(pf_issue("panel_without_art", "error", where + "/frames/" + frame->id,
                                          num(page.index) + " ページのコマ " + str_or(core::dict_get(panel, "slot"), frame->id) + " に採用した絵が無い"));
            }
        }
        for (const core::StoryLine* line : episode.story_for_page(page.index)) {
            if (!line->x_mm.truthy() && !line->y_mm.truthy()) {
                errors.push_back(pf_issue("line_unplaced", "error", where + "/lines/" + line->id,
                                          num(page.index) + " ページの台詞「" + head(line->text, 12) + "」に位置が無い"));
            }
            // (TEXT-01: a ruby that needs review stops the official export)
            if (const std::int64_t n = core::ruby::review_count(*line); n > 0) {
                errors.push_back(pf_issue("ruby_review", "error", where + "/lines/" + line->id,
                                          num(page.index) + " ページの台詞「" + head(line->text, 12) + "」に要確認のルビが " + std::to_string(n) + " つある",
                                          "台詞の欄で振り直すか外す"));
            }
        }
        for (const core::Layer& layer : page.layers) {
            // (smart-objects@1: a picture's smart object as placed art — its file there, its resolution where it lands)
            if (layer.kind == LayerKind::Smart && layer.exportable && layer.visible) {
                const core::SmartContents* contents = core::smart::contents_of(episode, layer);
                if (contents == nullptr || contents->kind != "file") continue;
                const std::string lwhere = where + "/layers/" + layer.id;
                std::error_code ec;
                if (!episode.smart_files.contains(contents->asset) &&
                    (!storage::AssetStore::is_ref(contents->asset) || !storage::AssetStore::is_suffix(contents->suffix) ||
                     !fs::is_regular_file(store.path(contents->asset, contents->suffix), ec))) {
                    errors.push_back(pf_issue("asset_missing", "error", lwhere,
                                              num(page.index) + " ページの画像 " + head(contents->asset, 19) + "… が assets/ に無い"));
                    continue;
                }
                const core::smart::Matrix m = core::smart::matrix_of(layer);
                const double across = std::hypot(m.a, m.b);
                if (across <= 0 || contents->dpi <= 0) continue;
                const double dpi = core::py_round(contents->dpi / across, 1);
                const std::string frame_id = layer.frame_id ? *layer.frame_id : std::string("None");
                dpi_table.push_back(Json{{"page", page.index.json()}, {"frame_id", layer.frame_id ? Json(*layer.frame_id) : Json(nullptr)}, {"dpi", dpi}});
                if (dpi < options.min_dpi) {
                    (options.force ? warnings : errors)
                        .push_back(pf_issue("low_dpi", options.force ? "warning" : "error", lwhere,
                                            num(page.index) + " ページのコマ " + frame_id + " の実効解像度が " + fixed(dpi, 0) + " dpi（" +
                                                std::to_string(options.min_dpi) + " 未満）",
                                            "高解像度の画像に置き換えるか、--force で通す"));
                }
                continue;
            }
            if (layer.kind != LayerKind::Placed || !layer.exportable || !layer.visible) continue;  // (preflight.art_layers)
            const std::string lwhere = where + "/layers/" + layer.id;
            const std::string frame_id = layer.frame_id ? *layer.frame_id : std::string("None");
            const bool asset = layer.asset && !layer.asset->empty();
            if (asset) {
                std::error_code ec;
                if (!fs::is_regular_file(store.path(*layer.asset, ".png"), ec)) {
                    errors.push_back(pf_issue("asset_missing", "error", lwhere,
                                              num(page.index) + " ページの画像 " + head(*layer.asset, 19) + "… が assets/ に無い"));
                    continue;
                }
            }
            std::optional<double> dpi;  // (preflight.layer_dpi)
            if (asset && layer.placement_mm) {
                if (const auto size = image_size(store, *layer.asset)) {
                    const Num& width = layer.placement_mm->width;
                    const double effective = width > Num(0) ? static_cast<double>(size->first) / (width.value() / 25.4) : 0.0;
                    dpi = core::py_round(effective, 1);
                }
            }
            if (dpi) {
                dpi_table.push_back(Json{{"page", page.index.json()}, {"frame_id", layer.frame_id ? Json(*layer.frame_id) : Json(nullptr)}, {"dpi", *dpi}});
                if (*dpi < options.min_dpi) {
                    (options.force ? warnings : errors)
                        .push_back(pf_issue("low_dpi", options.force ? "warning" : "error", lwhere,
                                            num(page.index) + " ページのコマ " + frame_id + " の実効解像度が " + fixed(*dpi, 0) + " dpi（" +
                                                std::to_string(options.min_dpi) + " 未満）",
                                            "高解像度化した候補を取り込むか、--force で通す"));
                }
            }
            const std::optional<Json> cand = candidate_for(page, layer);
            const Json origin = core::py_or(cand_get(cand, "origin"), Json::object());
            if (core::py_truthy(cand_get(cand, "upscaled"))) {  // (enlarged: prints at size, but nothing more was drawn)
                const Json up = core::subscript(*cand, "upscaled");
                const Json* scale = core::dict_get(up, "scale");
                const Json* method = core::dict_get(up, "method");
                if (!dpi_table.empty()) {
                    Json& last = dpi_table.back();
                    if (core::py_equals(last["frame_id"], layer.frame_id ? Json(*layer.frame_id) : Json(nullptr))) {
                        last["upscaled"] = scale != nullptr ? *scale : Json(nullptr);
                    }
                }
                warnings.push_back(pf_issue("upscaled", "warning", lwhere,
                                            num(page.index) + " ページのコマ " + frame_id + " の絵は " + core::py_str(scale != nullptr ? *scale : Json(nullptr)) +
                                                " 倍に拡大したもの（" + core::py_str(method != nullptr ? *method : Json(nullptr)) + "。描き込みは元の大きさのまま）"));
            }
            const Json drawn = drawn_origin(page, layer, cand);
            const Json* drawn_kind = core::dict_get(drawn, "kind");
            const Json* kind = core::dict_get(origin, "kind");
            if (drawn_kind != nullptr && drawn_kind->is_string() && drawn_kind->get_ref<const std::string&>() == "fixture") {
                (options.allow_fixture ? warnings : errors)
                    .push_back(pf_issue("fixture_image", options.allow_fixture ? "warning" : "error", lwhere,
                                        num(page.index) + " ページに試験用の画像（fixture）がある", "本番では使えない。--allow-fixture で通す"));
            } else if (!cand || (kind != nullptr && kind->is_string() && kind->get_ref<const std::string&>() == "agent" &&
                                 !core::py_truthy(core::py_or(core::py_get(origin, "tool_id"), core::py_get(origin, "model"))))) {
                warnings.push_back(pf_issue("provenance_missing", "warning", lwhere,
                                            num(page.index) + " ページのコマ " + frame_id + " の画像の来歴（ツール・モデル）が記録されていない"));
            }
        }
    }
    // (a monochrome book written in colour: the printer sees grey fringes on every dot)
    const bool mono = std::any_of(episode.pages.begin(), episode.pages.end(), [](const auto& p) { return p->spec.expression != "color"; });
    if (options.color && *options.color == "rgb" && mono) {
        (options.force ? warnings : errors)
            .push_back(pf_issue("mono_as_colour", options.force ? "warning" : "error", "/color", "モノクロの原稿を RGB で書き出そうとしている",
                                "color を auto（グレー）か bitonal（2 階調）にする"));
    }
    if (studio_project) {
        std::sort(needed_sheets.begin(), needed_sheets.end(), py_sort_less);
        for (const Json& cid : needed_sheets) {
            const Json* character = characters.find(cid);
            const Json* locked = character != nullptr ? core::dict_get(*character, "locked") : nullptr;
            if (locked == nullptr || !core::py_truthy(*locked)) {
                errors.push_back(pf_issue("sheet_not_approved", "error", "/characters/" + core::py_str(cid), core::py_str(cid) + " の設定画が承認されていない"));
            }
        }
        // P2: Visual distinction check across approved character sheets (face_asset / asset) at thumbnail scale.
        struct FaceSignature {
            std::string id;
            double mean = 0.0;
            double sigma = 0.0;
            std::array<double, 64> grid{};
        };
        std::vector<FaceSignature> sigs;
        for (const auto& [cid_json, ch_val] : characters.items) {
            if (!ch_val.is_object()) continue;
            const Json* locked = core::dict_get(ch_val, "locked");
            if (locked == nullptr || !core::py_truthy(*locked)) continue;
            std::string asset_ref;
            for (const Json& ref : core::iterate(core::py_get(ch_val, "refs", Json::array()))) {
                if (!ref.is_object()) continue;
                const Json* rk = core::dict_get(ref, "kind");
                const Json* ra = core::dict_get(ref, "asset");
                if (ra == nullptr || !ra->is_string() || ra->get<std::string>().empty()) continue;
                if (rk != nullptr && *rk == Json("face")) {
                    asset_ref = ra->get<std::string>();
                    break;
                }
                if (asset_ref.empty() && rk != nullptr && *rk == Json("sheet")) {
                    asset_ref = ra->get<std::string>();
                }
            }
            if (asset_ref.empty() && locked->is_object()) {
                if (const Json* fa = core::dict_get(*locked, "face_asset"); fa != nullptr && fa->is_string()) asset_ref = fa->get<std::string>();
            }
            if (asset_ref.empty()) continue;
            const auto raw_bytes = store.get_bytes(asset_ref, ".png");
            if (!raw_bytes) continue;
            try {
                const render::Image img = render::open_image(*raw_bytes).convert("L").resize(render::Size{32, 32}, render::Resample::Box);
                const std::string bytes = img.tobytes();
                if (bytes.size() != 1024) continue;
                double sum = 0.0, sq = 0.0;
                for (unsigned char b : bytes) {
                    const double v = static_cast<double>(b);
                    sum += v;
                    sq += v * v;
                }
                FaceSignature fsig;
                fsig.id = core::py_str(cid_json);
                fsig.mean = sum / 1024.0;
                fsig.sigma = std::sqrt(std::max(0.0, sq / 1024.0 - fsig.mean * fsig.mean));
                if (fsig.sigma < 4.0) continue;  // skip synthetic flat-grey test placeholder rectangles
                for (int gy = 0; gy < 8; ++gy) {
                    for (int gx = 0; gx < 8; ++gx) {
                        double cell = 0.0;
                        for (int dy = 0; dy < 4; ++dy) {
                            for (int dx = 0; dx < 4; ++dx) {
                                const unsigned char px =
                                    static_cast<unsigned char>(bytes[static_cast<std::size_t>((gy * 4 + dy) * 32 + (gx * 4 + dx))]);
                                cell += (255.0 - static_cast<double>(px)) / 255.0;  // normalized ink density 0..1
                            }
                        }
                        fsig.grid[static_cast<std::size_t>(gy * 8 + gx)] = cell / 16.0;
                    }
                }
                sigs.push_back(std::move(fsig));
            } catch (const std::exception&) {
            }
        }
        for (std::size_t i = 0; i < sigs.size(); ++i) {
            for (std::size_t j = i + 1; j < sigs.size(); ++j) {
                double sq_diff = 0.0;
                for (std::size_t k = 0; k < 64; ++k) {
                    const double d = sigs[i].grid[k] - sigs[j].grid[k];
                    sq_diff += d * d;
                }
                const double rms = std::sqrt(sq_diff / 64.0);
                if (rms < 0.048 && std::fabs(sigs[i].mean - sigs[j].mean) < 12.0) {
                    warnings.push_back(pf_issue(
                        "sheet_visually_similar", "warning", "/characters/" + sigs[j].id,
                        "キャラ " + sigs[i].id + " と " + sigs[j].id +
                            " の承認済み設定画（顔アップ）の明度・シルエット分布が非常に近く、縮小表示で見分けにくいおそれがあります",
                        "眼鏡・襟元・髪色トーン差などの視覚記号を追加して設定画を更新する"));
                }
            }
        }
    }
    const bool ok = errors.empty();
    return Json{{"ok", ok}, {"errors", errors}, {"warnings", warnings}, {"dpi", dpi_table}, {"min_dpi", options.min_dpi}};
}

Json preflight(const core::Document& episode, const fs::path& project) {
    Json report = studio_check(episode, project, StudioCheck{});
    return Json{{"errors", std::move(report["errors"])}, {"warnings", std::move(report["warnings"])}};
}

Json book(const core::Document& episode, const std::optional<fs::path>& project) {
    // (a book whose pages are still being read: the ones not read yet would be found empty, their problems not at all)
    if (!episode.deferred.empty()) throw core::Error("page_not_loaded", "the book's pages are still being read: try again in a moment");
    Json issues = Json::array();
    for (const auto& page : episode.pages) {
        for (Json& found : page_issues(episode, *page)) issues.push_back(std::move(found));
    }
    if (project && (episode.strict_gates || core::py_truthy(episode.studio))) {
        Json report;
        try {
            report = preflight(episode, *project);
        } catch (const render::NotYetPorted&) {
            throw;
        } catch (const std::exception&) {  // (Python's `except Exception`: no preflight issues)
            report = Json{{"errors", Json::array()}, {"warnings", Json::array()}};
        }
        for (const auto& [level, key] : {std::pair{"error", "errors"}, std::pair{"warning", "warnings"}}) {
            for (const Json& item : report[key]) {
                const Json* where_value = core::get(item, "where");
                if (where_value == nullptr || !core::py_truthy(*where_value)) where_value = core::get(item, "path");
                const std::string where = where_value != nullptr && core::py_truthy(*where_value) ? core::py_str(*where_value) : std::string();
                Json page_no = nullptr;
                std::vector<std::string> parts;
                std::size_t start = 0;
                for (std::size_t at = where.find('/'); ; at = where.find('/', start)) {
                    parts.push_back(where.substr(start, at == std::string::npos ? std::string::npos : at - start));
                    if (at == std::string::npos) break;
                    start = at + 1;
                }
                if (parts.size() > 2 && parts[1] == "pages" && !parts[2].empty() &&
                    std::all_of(parts[2].begin(), parts[2].end(), [](char c) { return c >= '0' && c <= '9'; })) {
                    page_no = core::py_int(Json(parts[2]));
                }
                issues.push_back(Json{{"level", level},
                                      {"code", core::get_or(item, "code", nullptr)},
                                      {"page", page_no},
                                      {"message", core::get_or(item, "message", nullptr)},
                                      {"box", nullptr},
                                      {"target", Json{{"kind", "page"}, {"id", nullptr}}}});
            }
        }
    }
    std::int64_t errors = 0, warnings = 0;
    for (const Json& found : issues) {
        if (found["level"] == "error") ++errors;
        if (found["level"] == "warning") ++warnings;
    }
    return Json{{"ok", errors == 0}, {"issues", issues}, {"errors", errors}, {"warnings", warnings}};
}

}  // namespace genko::formats::checks
