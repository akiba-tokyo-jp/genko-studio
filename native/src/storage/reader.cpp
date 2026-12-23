#include "storage/reader.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <span>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "core/adjust.hpp"
#include "core/lut3d.hpp"
#include "core/brushes.hpp"
#include "core/channels.hpp"
#include "core/command_bus.hpp"
#include "core/covers.hpp"
#include "core/color_raster.hpp"
#include "core/exposure.hpp"
#include "core/ink.hpp"
#include "core/ids.hpp"
#include "core/pyconv.hpp"
#include "core/ruby.hpp"
#include "core/filter_kinds.hpp"
#include "core/vanishing.hpp"
#include "core/smart.hpp"
#include "core/strokes.hpp"
#include "core/masks.hpp"
#include "core/vector.hpp"
#include "core/file_info.hpp"
#include "core/psd_keep.hpp"
#include "core/brush_dabs.hpp"
#include "core/patterns.hpp"
#include "core/variables.hpp"
#include "core/image_assets.hpp"
#include "core/layer_styles.hpp"
#include "core/type_text.hpp"
#include "core/groups.hpp"
#include "core/layer_basics.hpp"
#include "core/artboards.hpp"
#include "core/pixel_aspect.hpp"
#include "core/font_catalog.hpp"
#include "core/pose_library.hpp"
#include "core/fukidashi.hpp"
#include "core/komawari.hpp"
// PC5 J-0 (制作の補助)
#include "core/annotations.hpp"
#include "core/layer_comps.hpp"
#include "core/measure.hpp"
#include "core/slices.hpp"
#include "core/video.hpp"
#include "storage/asset_store.hpp"
#include "storage/fsutil.hpp"

namespace genko::storage {

namespace fs = std::filesystem;
using core::Json;
using core::Num;
using core::NumList;
using core::Point;

namespace {

constexpr std::array<std::string_view, 29> kTopKeys{
    "version", "revision", "title", "episode", "binding", "start_side", "strict_gates", "autosave",
    "font_path", "page_locks", "brush", "nombre", "spec", "bible", "tickets", "studio", "pages", "story",
    // v4
    "min_reader", "writer", "book_id", "features",
    // smart-objects@1
    "smart_contents",
    // patterns@1 (PC4)
    "patterns",
    // layer-styles@1 (PC4 E6)
    "global_light",
    // type@1 (PC5 G-0)
    "type_styles",
    // fukidashi@1 (the generation of the balloons' geometry: core/fukidashi.hpp)
    "balloon_geometry",
    // variables@1 (PC5 I-d)
    "variables",
    // image-assets@1 (PC5 I-f)
    "generator"};

constexpr std::array<std::string_view, 21> kPageKeys{
    "id", "art_ok", "plan", "index", "note", "name_ok", "stage", "spread_with", "numero", "onion_from", "lt_threshold",
    "effects", "ruler", "rulers", "prims", "frames", "layers", "texts", "fills", "name_strokes", "ink_strokes"};

// The keys Python reads (or recomputes, like stroke_count) at the other levels; any other key there is lost on
// saving, in Python as here.
constexpr std::array<std::string_view, 11> kSpecKeys{"width_mm", "height_mm", "dpi", "bleed_mm", "inner_margin_mm",
                                                     "trim_w_mm", "trim_h_mm", "margins_mm", "expression", "preset",
                                                     // image-grid@1 (PC4)
                                                     "grid"};
constexpr std::array<std::string_view, 8> kBrushKeys{"rgb", "width_mm", "stabilize", "taper", "curve", "custom",
                                                     // brushes@1 (PC4)
                                                     "kind", "background_rgb"};
constexpr std::array<std::string_view, 3> kBibleKeys{"plot", "characters", "constraints"};
constexpr std::array<std::string_view, 4> kRectKeys{"x", "y", "width", "height"};
constexpr std::array<std::string_view, 15> kFrameKeys{"id", "rect", "split_axis", "clip", "bleed", "border_mm",
                                                      "children", "panel", "poly", "split", "custom", "curves",
                                                      "line", "corner_mm",
                                                      // komawari@1 (K1)
                                                      "over"};
constexpr std::array<std::string_view, 21> kLineKeys{"id", "page_index", "text", "speaker", "frame_id", "ruby",
                                                     "x_mm", "y_mm", "w_mm", "h_mm", "balloon", "tail", "wrap",
                                                     "ruby_runs", "ruby_spans", "path", "emphasis_runs", "style_runs",
                                                     "style", "tails",
                                                     // type@1 (PC5 G-0)
                                                     "native_type"};
constexpr std::array<std::string_view, 57> kLayerKeys{
    "id", "role", "kind", "visible", "exportable", "strokes", "raster_relpath", "fill_rgb", "lpi", "density",
    "region", "opacity", "material_id", "angle", "title", "blend", "clip", "lock_alpha", "locked", "panel_clip",
    "panel_each", "patches", "tone", "parent_id", "asset", "mask", "color", "reference", "fill", "adjust", "effect",
    "color_prints", "screen", "source", "strokes_blob", "stroke_count",
    // placed layers only
    "frame_id", "placement_mm", "fit", "clip_to", "finish", "color_raster", "ink_raster",
    // smart-objects@1
    "smart",
    // PC3 (pen-shapes@1, vector@1, transform@1)
    "shapes_blob", "shape_count", "vector_mask", "link", "lock_position",
    // PC4 (psd-keep@1)
    "native_psd",
    // PC4 E6 (layer-styles@1)
    "style",
    // PC5 G-0 (type@1)
    "type",
    // PC5 I-b (groups@1)
    "group",
    // PC5 I-a (layer-locks@1, blend-channels@1)
    "lock_all", "lock_nest", "blend_channels",
    // buchinuki@1
    "above_frames"};
constexpr std::array<std::string_view, 5> kPlacedOnlyKeys{"frame_id", "placement_mm", "fit", "clip_to", "finish"};
constexpr std::array<std::string_view, 5> kMaskKeys{"enabled", "asset",
                                                    // masks@1 (PC3)
                                                    "linked", "density", "feather_mm"};
constexpr std::array<std::string_view, 15> kPackedStrokeKeys{"id", "kind", "width_mm", "xy", "p", "rgb", "opacity", "r", "po", "color_rgb",
                                                             // brushes@1 (PC4)
                                                             "tilt", "time_ms", "wheel", "flow", "background_rgb"};
constexpr std::array<std::string_view, 16> kDictStrokeKeys{"id", "points", "pressure", "width_mm", "kind", "rgb",
                                                           "opacity", "rotation", "po", "pressure_opacity", "color_rgb",
                                                           // brushes@1 (PC4)
                                                           "tilt", "time_ms", "wheel", "flow", "background_rgb"};

template <std::size_t N>
bool in(const std::array<std::string_view, N>& keys, std::string_view key) {
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

const Json* find(const Json& object, std::string_view key) {
    if (!object.is_object()) return nullptr;
    const auto it = object.find(std::string(key));
    return it == object.end() ? nullptr : &*it;
}

std::string at_key(const std::string& at, std::string_view key) { return core::json_pointer_append(at, key); }
std::string at_index(const std::string& at, std::size_t i) { return core::json_pointer_append(at, i); }

// The drawing build's check of an ICC profile (set_profile_check), set once when the program starts.
ProfileCheck& profile_check() {
    static ProfileCheck check;
    return check;
}

// The drawing build's check of a paper picture (set_paper_check), set once when the program starts.
PaperCheck& paper_check() {
    static PaperCheck check;
    return check;
}

[[noreturn]] void format_error(const std::string& at, const std::string& message) {
    throw core::Error("format", message + (at.empty() ? std::string() : " (at " + at + ")"), at);
}

class Reader {
public:
    Reader(const fs::path& dir, const LoadOptions& options, LoadReport& report, const core::ParseRepairs& repairs)
        : store_(dir), dir_(dir), options_(options), report_(report) {
        for (const auto& pointer : repairs.nonfinite) {
            nonfinite_.insert(pointer);
            repair(pointer, "NaN or Infinity (Genko never writes these) read as null");
        }
        for (const auto& pointer : repairs.inexact) {
            repair(pointer, "an integer beyond 64 bits read as the nearest double");
        }
    }

    core::Document migrate(const Json& payload);

private:
    AssetStore store_;
    fs::path dir_;
    LoadOptions options_;
    LoadReport& report_;
    std::size_t color_bytes_ = 0;
    // LoadOptions::assets_of_page: the page being read now is not that one (its strokes and pictures are left unread)
    bool skip_assets_ = false;
    // fukidashi@1: the book does not say its balloons' generation (a book of before): its hand-drawn ovals grow as read
    bool grow_ovals_ = false;
    std::unordered_set<std::string> nonfinite_;
    std::unordered_map<std::string, core::StrokeListPtr> blobs_;  // strokes read in this load (Python's blobcache)
    // Scope is one book load; immutable bytes are owned by the resulting layers.
    std::unordered_map<std::string, core::Bytes> color_blobs_;
    // color-mode@1: the ICC profiles read (by ref; null when one could not be read)
    std::unordered_map<std::string, core::Bytes> profiles_;
    // PC2a (adjustments@1): the 3D lookup tables the color_lookup corrections use (by ref; only those read well)
    std::map<std::string, core::Bytes> luts_;

    void issue(std::string kind, std::string pointer, std::string ref, std::string message) {
        report_.issues.push_back(LoadIssue{std::move(kind), std::move(pointer), std::move(ref), std::move(message)});
    }
    void repair(const std::string& pointer, std::string message) { issue("repair", pointer, {}, std::move(message)); }

    bool was_nonfinite(const Json& value, const std::string& here) const {
        return value.is_null() && nonfinite_.contains(here);
    }

    template <std::size_t N>
    void check_keys(const Json& object, const std::array<std::string_view, N>& known, const std::string& at,
                    std::string_view what) {
        for (const auto& [key, value] : object.items()) {
            if (!in(known, key)) {
                issue("unknown_key", at_key(at, key), {},
                      "the " + std::string(what) + " key " + core::py_repr_str(key) +
                          " is not read by this build (nor by Python's) and would not be written back");
            }
        }
    }

    // --- values Python keeps as they were read ------------------------------------------------------------------

    bool asis_bool(const Json& object, std::string_view key, bool fallback, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr) return fallback;
        if (v->is_boolean()) return v->get<bool>();
        const std::string here = at_key(at, key);
        if (!was_nonfinite(*v, here)) {
            repair(here, "expected true or false, found " + core::py_repr(*v) + "; read as its truth value");
        }
        return core::py_truthy(*v);
    }

    std::string asis_str(const Json& object, std::string_view key, std::string fallback, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr) return fallback;
        if (v->is_string()) return v->get<std::string>();
        const std::string here = at_key(at, key);
        if (!was_nonfinite(*v, here)) repair(here, "expected a string, found " + core::py_repr(*v));
        return v->is_null() ? fallback : core::py_str(*v);
    }

    std::string required_str(const Json& object, std::string_view key, const std::string& at) {
        if (find(object, key) == nullptr) format_error(at, "missing key " + core::py_repr_str(key));
        return asis_str(object, key, {}, at);
    }

    std::optional<std::string> asis_opt_str(const Json& object, std::string_view key, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr || v->is_null()) return std::nullopt;
        if (v->is_string()) return v->get<std::string>();
        repair(at_key(at, key), "expected a string or null, found " + core::py_repr(*v));
        return core::py_str(*v);
    }

    std::optional<Num> num_of(const Json& v, const std::string& here) {
        if (auto n = Num::from_json(v)) return n;
        if (!was_nonfinite(v, here)) repair(here, "expected a number, found " + core::py_repr(v));
        return std::nullopt;
    }

    Num asis_num(const Json& object, std::string_view key, const Num& fallback, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr) return fallback;
        return num_of(*v, at_key(at, key)).value_or(fallback);
    }

    Num required_num(const Json& object, std::string_view key, const std::string& at) {
        if (find(object, key) == nullptr) format_error(at, "missing key " + core::py_repr_str(key));
        return asis_num(object, key, Num(0), at);
    }

    std::optional<Num> asis_opt_num(const Json& object, std::string_view key, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr || v->is_null()) return std::nullopt;
        return num_of(*v, at_key(at, key));
    }

    // obj.get(key) for a value Python keeps whatever it is (None when it is missing or null).
    static std::optional<Json> asis_json(const Json& object, std::string_view key) {
        const Json* v = find(object, key);
        if (v == nullptr || v->is_null()) return std::nullopt;
        // (make_optional: MSVC finds `return *v` ambiguous, as Json converts to any type)
        return std::make_optional<Json>(*v);
    }

    // --- values Python converts -----------------------------------------------------------------------------------

    double float_of(const Json& v, const std::string& here, double fallback) {
        if (was_nonfinite(v, here)) return fallback;
        const double d = core::py_float(v);
        if (std::isfinite(d)) return d;
        repair(here, "not a finite number; read as " + core::py_float_repr(fallback));
        return fallback;
    }

    // float(obj.get(key, fallback))
    double to_float(const Json& object, std::string_view key, double fallback, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr) return fallback;
        return float_of(*v, at_key(at, key), fallback);
    }

    // float(obj.get(key) or fallback)
    double to_float_or(const Json& object, std::string_view key, double fallback, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr || !core::py_truthy(*v)) return fallback;
        return float_of(*v, at_key(at, key), fallback);
    }

    static bool truthy_at(const Json& object, std::string_view key) {
        const Json* v = find(object, key);
        return v != nullptr && core::py_truthy(*v);
    }

    // bool(obj.get(key, fallback))
    static bool to_bool(const Json& object, std::string_view key, bool fallback) {
        const Json* v = find(object, key);
        return v == nullptr ? fallback : core::py_truthy(*v);
    }

    // str(obj.get(key) or fallback)
    static std::string to_str_or(const Json& object, std::string_view key, std::string fallback) {
        const Json* v = find(object, key);
        if (v == nullptr || !core::py_truthy(*v)) return fallback;
        return core::py_str(*v);
    }

    // What `for item in value` walks over (a list; a str's characters; a dict's keys).
    static Json iterable(const Json& value, const std::string& here) {
        if (value.is_array()) return value;
        if (value.is_string() || value.is_object()) return core::py_list(value);
        format_error(here, "'" + core::py_type_name(value) + "' object is not iterable");
    }

    // for item in obj.get(key, [])
    static Json items_at(const Json& object, std::string_view key, const std::string& at) {
        const Json* v = find(object, key);
        if (v == nullptr) return Json::array();
        return iterable(*v, at_key(at, key));
    }

    // list(obj.get(key) or [])
    static Json list_or_empty(const Json& object, std::string_view key) {
        const Json* v = find(object, key);
        if (v == nullptr || !core::py_truthy(*v)) return Json::array();
        return core::py_list(*v);
    }

    // dict(obj.get(key) or {})
    static Json dict_or_empty(const Json& object, std::string_view key) {
        const Json* v = find(object, key);
        if (v == nullptr || !core::py_truthy(*v)) return Json::object();
        return core::py_dict(*v);
    }

    // dict(obj[key]) if isinstance(obj.get(key), dict) else None
    static std::optional<Json> dict_if_dict(const Json& object, std::string_view key) {
        const Json* v = find(object, key);
        if (v == nullptr || !v->is_object()) return std::nullopt;
        return std::make_optional<Json>(*v);
    }

    // dict(obj[key]) if obj.get(key) else None
    static std::optional<Json> dict_if_truthy(const Json& object, std::string_view key) {
        const Json* v = find(object, key);
        if (v == nullptr || !core::py_truthy(*v)) return std::nullopt;
        return core::py_dict(*v);
    }

    std::optional<Point> point_of(const Json& value, const std::string& here) {
        const Json items = iterable(value, here);
        if (items.size() == 2) {
            const auto x = Num::from_json(items[0]);
            const auto y = Num::from_json(items[1]);
            if (x && y) return Point{*x, *y};
        }
        repair(here, "expected a point [x, y], found " + core::py_repr(value));
        return std::nullopt;
    }

    // [tuple(pt) for pt in value]
    std::vector<Point> points_of(const Json& value, const std::string& here) {
        std::vector<Point> out;
        const Json items = iterable(value, here);
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (auto p = point_of(items[i], at_index(here, i))) out.push_back(*p);
        }
        return out;
    }

    // tuple(value), every item a number
    NumList numbers_of(const Json& value, const std::string& here) {
        NumList out;
        const Json items = iterable(value, here);
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (auto n = num_of(items[i], at_index(here, i))) out.push_back(*n);
        }
        return out;
    }

    std::vector<std::int64_t> ints_of(const Json& value, const std::string& here) {
        std::vector<std::int64_t> out;
        const Json items = iterable(value, here);
        for (const Json& item : items) out.push_back(core::py_int(item));
        return out;
    }

    // --- parts of a book -----------------------------------------------------------------------------------------

    core::PageSpec read_spec(const Json& raw);
    core::Rect read_rect(const Json& data, const std::string& at);
    core::Frame read_frame(const Json& data, const std::string& at);
    core::StoryLine read_line(const Json& data, const std::string& at);
    void read_ruby_spans(core::StoryLine& line, const Json& raw, const std::string& at);
    core::Layer read_layer(const Json& data, const std::string& at);
    core::Stroke read_stroke(const Json& raw, const std::string& at);
    void read_papers(core::Document& doc);
    // brushes@1, patterns@1 (PC4): the dab brushes' pictures, the brush state's kind and background; the book's patterns
    void read_brush_tips(core::Document& doc);
    void read_brush_state(const Json& brush, core::Document& doc);
    void read_patterns(const Json& payload, core::Document& doc);
    void read_lut(const Json& adjust, const std::string& at);
    core::StrokeListPtr read_strokes_blob(const Json& ref_value, const std::string& at);
    core::Bytes read_png(const Json& ref_value, const std::string& at, core::BlobMemo* memo);
    core::Bytes read_blob(const Json& ref_value, const std::string& at, core::BlobMemo* memo, std::string_view suffix,
                          std::string_view noun);
    core::Bytes read_legacy_raster(const std::string& relpath, const std::string& at);
    core::ColorModel read_color(Json& extra, const std::string& at);
    core::Bytes read_profile(const std::string& ref, core::ProfileSpace space, const std::string& at_profile);
    void check_ink_rasters(core::Page& page, const Json& raw, const std::string& at);
    void read_channels(core::Page& page, const std::string& at);
    // smart-objects@1: the book's smart object contents, and a page of them
    std::map<std::string, std::shared_ptr<const core::SmartContents>> read_smart_contents(const Json& payload, core::Binding binding);
    core::Page read_contents_page(const Json& raw, const std::string& at, const core::PageSpec& spec, core::Binding binding);
    // PC3 (vector@1, pen-shapes@1, transform@1, page-spec@1)
    void read_layer_vectors(core::Layer& layer, const Json& data, const std::string& at);
    core::vector::ShapeListPtr read_shapes_blob(const Json& ref_value, const std::string& at);
    void read_page_vectors(core::Page& page, const std::string& at);
    // PC4 (file-info@1, psd-keep@1)
    void read_layer_files(core::Layer& layer, const Json& data, const std::string& at);
    void read_page_files(core::Page& page, const std::string& at);
    void read_file_info(core::Document& doc);
    // PC5 J-0 (layer-comps@1, slices@1, annotations@1, measure@1)
    void read_page_production(core::Page& page, const std::string& at);
    void read_page_artboard(core::Page& page, const std::string& at);  // (PC5 I-c: artboards@1)
    void read_page_pixel_aspect(core::Page& page, const std::string& at);  // (PC5 H-f: pixel-aspect@1)
    void check_named(const std::string& ref, std::string_view suffix, const std::string& at, std::string_view noun);
    std::unordered_map<std::string, core::vector::ShapeListPtr> shape_blobs_;  // (shapes read in this load)
};

core::PageSpec Reader::read_spec(const Json& raw) {
    const std::string at = "/spec";
    if (!raw.is_object()) format_error(at, "the spec must be an object, not " + core::py_repr(raw));
    core::PageSpec spec;
    spec.width_mm = required_num(raw, "width_mm", at);
    spec.height_mm = required_num(raw, "height_mm", at);
    spec.dpi = required_num(raw, "dpi", at);
    spec.bleed_mm = required_num(raw, "bleed_mm", at);
    spec.inner_margin_mm = required_num(raw, "inner_margin_mm", at);
    spec.trim_w_mm = asis_opt_num(raw, "trim_w_mm", at);
    spec.trim_h_mm = asis_opt_num(raw, "trim_h_mm", at);
    if (const Json* margins = find(raw, "margins_mm"); margins && core::py_truthy(*margins)) {
        const std::string here = at_key(at, "margins_mm");
        NumList list;
        const Json items = iterable(*margins, here);
        for (std::size_t i = 0; i < items.size(); ++i) list.push_back(Num(float_of(items[i], at_index(here, i), 0.0)));
        spec.margins_mm = std::move(list);
    }
    spec.expression = asis_str(raw, "expression", "mono", at);
    spec.preset = asis_opt_str(raw, "preset", at);
    // (image-grid@1, PC4: the grid its 8-bit pages work at; one this build does not know is reported: read-only)
    if (const Json* grid = find(raw, "grid"); grid && !grid->is_null()) {
        try {
            spec.grid = core::grid_from_json(*grid);
        } catch (const core::Error& error) {
            issue("broken_value", at_key(at, "grid"), {}, error.what());
        }
    }
    check_keys(raw, kSpecKeys, at, "spec");
    return spec;
}

core::Rect Reader::read_rect(const Json& data, const std::string& at) {
    if (!data.is_object()) format_error(at, "a rect must be an object, not " + core::py_repr(data));
    core::Rect rect;
    rect.x = required_num(data, "x", at);
    rect.y = required_num(data, "y", at);
    rect.width = required_num(data, "width", at);
    rect.height = required_num(data, "height", at);
    check_keys(data, kRectKeys, at, "rect");
    return rect;
}

core::Frame Reader::read_frame(const Json& data, const std::string& at) {
    if (!data.is_object()) format_error(at, "a frame must be an object, not " + core::py_repr(data));
    core::Frame frame;
    frame.id = required_str(data, "id", at);
    const Json* rect = find(data, "rect");
    if (rect == nullptr) format_error(at, "missing key 'rect'");
    frame.rect = read_rect(*rect, at_key(at, "rect"));
    frame.split_axis = asis_opt_str(data, "split_axis", at);
    const Json children = items_at(data, "children", at);
    for (std::size_t i = 0; i < children.size(); ++i) {
        frame.children.push_back(read_frame(children[i], at_index(at_key(at, "children"), i)));
    }
    frame.clip = asis_bool(data, "clip", true, at);
    frame.bleed = asis_bool(data, "bleed", false, at);
    frame.border_mm = to_float(data, "border_mm", 0.8, at);
    frame.panel = asis_json(data, "panel");
    if (const Json* poly = find(data, "poly"); poly && core::py_truthy(*poly)) {
        frame.poly = points_of(*poly, at_key(at, "poly"));
    }
    frame.split = dict_if_truthy(data, "split");
    frame.custom = to_bool(data, "custom", false);
    if (const Json* curves = find(data, "curves"); curves && curves->is_array()) {
        std::vector<double> list;
        const std::string here = at_key(at, "curves");
        for (std::size_t i = 0; i < curves->size(); ++i) list.push_back(float_of((*curves)[i], at_index(here, i), 0.0));
        frame.curves = std::move(list);
    }
    frame.line = dict_if_dict(data, "line");
    frame.corner_mm = to_float_or(data, "corner_mm", 0.0, at);
    if (const Json* over = find(data, "over")) {  // (komawari@1: true or false; anything else, and the book is read-only)
        if (over->is_boolean()) {
            frame.over = over->get<bool>();
        } else {
            issue("broken_value", at_key(at, "over"), {}, "a panel's over is true or false, not " + core::py_repr(*over));
        }
    }
    check_keys(data, kFrameKeys, at, "frame");
    return frame;
}

core::StoryLine Reader::read_line(const Json& data, const std::string& at) {
    if (!data.is_object()) format_error(at, "a line must be an object, not " + core::py_repr(data));
    core::StoryLine line;
    line.id = required_str(data, "id", at);
    line.page_index = required_num(data, "page_index", at);
    line.text = required_str(data, "text", at);
    line.speaker = asis_str(data, "speaker", "", at);
    line.frame_id = asis_opt_str(data, "frame_id", at);
    line.ruby = asis_str(data, "ruby", "", at);
    line.x_mm = Num(to_float(data, "x_mm", 0.0, at));
    line.y_mm = Num(to_float(data, "y_mm", 0.0, at));
    line.w_mm = Num(to_float(data, "w_mm", 40.0, at));
    line.h_mm = Num(to_float(data, "h_mm", 20.0, at));
    line.balloon = asis_str(data, "balloon", "speech", at);
    if (const Json* tail = find(data, "tail"); tail && core::py_truthy(*tail)) {
        line.tail = point_of(*tail, at_key(at, "tail"));
    }
    line.wrap = asis_str(data, "wrap", "horizontal", at);
    for (const Json& item : list_or_empty(data, "ruby_runs")) {
        line.ruby_runs.push_back(iterable(item, at_key(at, "ruby_runs")));
    }
    if (const Json* spans = find(data, "ruby_spans"); spans != nullptr && !spans->is_null()) read_ruby_spans(line, *spans, at_key(at, "ruby_spans"));
    if (const Json* path = find(data, "path"); path && core::py_truthy(*path)) {
        line.path = points_of(*path, at_key(at, "path"));
    }
    for (const Json& item : list_or_empty(data, "emphasis_runs")) line.emphasis_runs.push_back(core::py_str(item));
    for (const Json& run : list_or_empty(data, "style_runs")) {
        if (!core::py_truthy(run)) continue;
        const Json items = iterable(run, at_key(at, "style_runs"));
        if (items.size() <= 1) continue;
        if (run.is_object()) format_error(at_key(at, "style_runs"), "a style run must be [words, {style}]");
        line.style_runs.emplace_back(core::py_str(items[0]), core::py_dict(items[1]));
    }
    line.style = dict_or_empty(data, "style");
    for (const Json& tail : list_or_empty(data, "tails")) line.tails.push_back(core::py_dict(tail));
    // (type@1, PC5 G-0: as the writer writes it; one that is not in its normal form, the book read-only:
    // core::type_text::validate_type below)
    if (const Json* native = find(data, "native_type"); native != nullptr && !native->is_null()) line.native_type = *native;
    check_keys(data, kLineKeys, at, "line");
    // (a book of before fukidashi@1: its hand-drawn ovals' boxes grown — their letters' boxes the boxes they had —, what
    // they hold from their corner moved with them, a border_mm of 0 made the hairline it drew: core/fukidashi.hpp; the
    // book says its balloons' generation from its next save)
    if (grow_ovals_) core::migrate_legacy_line(line);
    return line;
}

void Reader::read_lut(const Json& adjust, const std::string& at) {
    // PC2a (adjustments@1): a color_lookup's table (assets/<ab>/<64 hex>.gklut). One that is missing, is not the bytes its
    // name says or cannot be read makes the book read-only: it is never drawn with another table, nor written without
    // it. (The same table of several corrections read once.)
    if (adjust.value("kind", Json()) != Json("color_lookup")) return;
    const Json* lut = find(adjust, "lut");
    if (lut == nullptr || lut->is_null()) return;
    if (lut->is_string() && luts_.contains(lut->get<std::string>())) return;
    const std::string here = at_key(at, "lut");
    core::Bytes bytes = read_blob(*lut, here, nullptr, core::lut3d::kSuffix, "lookup table");
    if (!bytes) return;  // (missing, or not a ref: reported)
    const std::string& ref = lut->get_ref<const std::string&>();
    if (AssetStore::ref(*bytes) != ref) return;  // (another table in its place: reported by read_blob)
    try {
        (void)core::lut3d::decode(*bytes);
    } catch (const core::Error& error) {
        issue("broken_asset", here, ref, "the lookup table " + AssetStore::relpath(ref, core::lut3d::kSuffix) + " cannot be read: " + error.what());
        return;
    }
    luts_.emplace(ref, std::move(bytes));
}

void Reader::read_papers(core::Document& doc) {
    // BRUSH-01: the pictures of the brushes' papers. A brush whose paper cannot be read, or whose picture is missing, is
    // not the picture its name says or cannot be drawn makes the book read-only: it is never drawn without its paper (nor
    // with another picture), nor written without it. A "paper" that is not this build's (core::is_paper) is not one.
    std::set<std::string> checked;
    for (const auto& [name, brush] : doc.brush_custom.items()) {
        const Json* paper = find(brush, "paper");
        if (paper == nullptr || !core::is_paper(*paper)) continue;
        const std::string at = at_key(at_key(at_key("/brush", "custom"), name), "paper");
        std::string ref;
        try {
            ref = core::paper_from_json(*paper).asset;
        } catch (const core::Error& error) {
            issue("broken_asset", at, {}, std::string("the paper of this brush cannot be read: ") + error.what());
            continue;
        }
        if (doc.papers.contains(ref) || !checked.insert(ref).second) continue;  // (each picture once)
        const std::string at_asset = at_key(at, "asset");
        core::Bytes png = read_png(*find(*paper, "asset"), at_asset, nullptr);
        if (!png) continue;  // (missing: reported)
        if (AssetStore::ref(*png) != ref) {
            if (!options_.verify_hashes) {
                issue("hash_mismatch", at_asset, ref, "the picture " + AssetStore::relpath(ref, ".png") + " does not hold the bytes its name says");
            }
            continue;  // (another picture in its place: not this paper)
        }
        if (const PaperCheck& check = paper_check()) {
            if (const auto why = check(*png)) {
                issue("broken_asset", at_asset, ref, "the paper picture " + AssetStore::relpath(ref, ".png") + " cannot be drawn: " + *why);
                continue;
            }
        }
        doc.papers.emplace(ref, std::move(png));
    }
}

void Reader::read_brush_tips(core::Document& doc) {
    // brushes@1 (PC4): the pictures the dab brushes name (a sampled tip, the dual brush's, a texture's tile). One that is
    // missing or is not the bytes its name says makes the book read-only (read_blob reports it; validate_brushes then
    // finds it not held): a dab brush is never drawn without its picture, nor written without it.
    for (const std::string& ref : core::dab_asset_refs(doc.brush_custom)) {
        if (doc.brush_tips.contains(ref)) continue;
        core::Bytes png = read_blob(Json(ref), "/brush/custom", nullptr, ".png", "brush picture");
        if (!png || AssetStore::ref(*png) != ref) continue;  // (missing, or another picture in its place: reported)
        doc.brush_tips.emplace(ref, std::move(png));
    }
}

void Reader::read_brush_state(const Json& brush, core::Document& doc) {
    // brushes@1 (PC4): the brush state's kind (a brush's key) and background colour; one that is not is reported (the
    // book opens read-only) and not taken
    if (const Json* kind = find(brush, "kind"); kind != nullptr && !kind->is_null()) {
        if (kind->is_string()) {
            doc.brush_kind = kind->get<std::string>();
        } else {
            issue("broken_value", "/brush/kind", {}, "the brush state's kind must be a brush's key");
        }
    }
    if (const Json* rgb = find(brush, "background_rgb"); rgb != nullptr && !rgb->is_null()) {
        std::vector<std::int64_t> values;
        if (rgb->is_array()) {
            for (const Json& v : *rgb) {
                if (!v.is_number_integer()) break;
                values.push_back(v.get<std::int64_t>());
            }
        }
        if (rgb->is_array() && values.size() == rgb->size()) {
            doc.brush_background_rgb = std::move(values);
        } else {
            issue("broken_value", "/brush/background_rgb", {}, "the brush state's background_rgb must be three whole numbers 0..255");
        }
    }
}

void Reader::read_patterns(const Json& payload, core::Document& doc) {
    // patterns@1 (PC4): the patterns the book keeps and their pictures. One that cannot be read is reported (the book
    // opens read-only) and not taken: written again, the book would lose it; a picture missing, or not the bytes its
    // name says, likewise (read_blob reports it).
    const Json* raw = find(payload, "patterns");
    if (raw == nullptr || raw->is_null()) return;
    if (!raw->is_array()) {
        issue("broken_value", "/patterns", {}, "the patterns must be a list, not " + core::py_repr(*raw));
        return;
    }
    for (std::size_t i = 0; i < raw->size(); ++i) {
        const std::string at = at_index("/patterns", i);
        core::Pattern pattern;
        try {
            pattern = core::pattern_from_json((*raw)[i]);
        } catch (const core::Error& error) {
            issue("broken_value", at, {}, error.what());
            continue;
        }
        if (!doc.pattern_files.contains(pattern.asset)) {
            core::Bytes bytes = read_blob(Json(pattern.asset), at_key(at, "asset"), nullptr, core::pattern_suffix(pattern), "pattern picture");
            if (bytes && AssetStore::ref(*bytes) == pattern.asset) doc.pattern_files.emplace(pattern.asset, std::move(bytes));
        }
        doc.patterns.push_back(std::move(pattern));
    }
}

// ruby-layout@1: the line's rubies by place ({start, end, base, ruby, font?, scale?, align?, gap_mm?, tracking?,
// review?} each, core/ruby.hpp), ruby_runs their mirror. What is not as the writer writes it is reported (the book
// opens read-only); accepted, it is what is read here: a ruby read as far as it can be (a place of numbers that are not
// whole, no base: the text there, a review that is not a reason) or not fitting the text (outside it, its base not the
// text there, over a drawn one) is kept as needing review where it was, its range cut to the text — that ruby only,
// never dropped, never drawn by its run's first-occurrence rule. A list that is not one keeps the runs it mirrored as
// needing review (where each goes cannot be told). An item with no reading holds no ruby: left out (said). A ruby's
// setting out of its bounds is the line's look (said).
void Reader::read_ruby_spans(core::StoryLine& line, const Json& raw, const std::string& at) {
    std::vector<core::RubySpan> spans;
    if (!raw.is_array()) {
        repair(at, "ruby_spans must be a list of {start, end, base, ruby, review?, settings?}: the rubies its runs mirrored read as "
                   "needing review (ambiguous), none drawn");
        for (const Json& run : line.ruby_runs) {
            if (!run.is_array() || run.size() < 2 || !core::py_truthy(run[0]) || !core::py_truthy(run[1])) continue;
            core::RubySpan span;
            span.base = core::py_str(run[0]);
            span.ruby = core::py_str(run[1]);
            span.review = "ambiguous";
            spans.push_back(std::move(span));
        }
        line.ruby_runs = core::ruby::runs_of(spans);
        line.ruby_spans = std::move(spans);
        return;
    }
    std::vector<bool> loose;  // (read only as far as it could be)
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const Json& item = raw[i];
        const std::string here = at_index(at, i);
        const Json* reading = item.is_object() ? find(item, "ruby") : nullptr;
        if (reading == nullptr || !reading->is_string() || reading->get_ref<const std::string&>().empty()) {
            repair(here, "a ruby without its reading (ruby: a text) holds no ruby: left out");
            continue;
        }
        core::RubySpan span;
        span.ruby = reading->get<std::string>();
        bool whole = true;
        const auto place = [&](const char* key) -> std::int64_t {
            const Json* v = find(item, key);
            if (v != nullptr && v->is_number_integer() && !(v->is_number_unsigned() && v->get<std::uint64_t>() > (1ULL << 62))) {
                return v->get<std::int64_t>();
            }
            whole = false;
            if (v != nullptr && v->is_number_float() && std::isfinite(v->get<double>())) {
                return static_cast<std::int64_t>(std::floor(std::clamp(v->get<double>(), -1e15, 1e15)));
            }
            return 0;
        };
        span.start = place("start");
        span.end = place("end");
        if (const Json* base = find(item, "base"); base != nullptr && base->is_string()) {
            span.base = base->get<std::string>();
        } else {
            whole = false;
        }
        if (const Json* review = find(item, "review"); review != nullptr && !review->is_null()) {
            if (review->is_string()) {
                span.review = review->get<std::string>();
            } else {
                whole = false;
            }
        }
        for (const auto& [key, value] : item.items()) {
            if (key == "start" || key == "end" || key == "base" || key == "ruby" || key == "review") continue;
            // (each ruby's own settings: one out of its bounds is the line's look again, reported)
            bool setting = false;
            try {
                setting = core::ruby::set_setting(span, key, value);
            } catch (const core::OpError& error) {
                setting = true;
                repair(at_key(here, key), std::string(error.what()) + ": read as not set (the line's look)");
            }
            if (!setting) {
                issue("unknown_key", at_key(here, key), {},
                      "the ruby key " + core::py_repr_str(key) + " is not read by this build and would not be written back");
            }
        }
        if (!whole) repair(here, "a ruby must have whole-number start and end and a base and reading text: read as needing review");
        spans.push_back(std::move(span));
        loose.push_back(!whole);
    }
    // each against the text: one that does not fit it needs review (cut to the text), the others are as they were
    std::int64_t n = 0;
    bool counted = true;
    try {
        n = core::ruby::count(line.text);
    } catch (const core::Error&) {
        counted = false;
    }
    const auto reason = [](const std::string& review) { return review == "edited" || review == "ambiguous" || review == "unplaced"; };
    std::vector<std::size_t> order(spans.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&spans](std::size_t x, std::size_t y) {
        return spans[x].start != spans[y].start ? spans[x].start < spans[y].start : spans[x].end < spans[y].end;
    });
    std::vector<core::RubySpan> sorted;
    std::int64_t drawn_end = 0;
    for (const std::size_t i : order) {
        core::RubySpan span = spans[i];
        bool fits = counted && !loose[i] && (span.review.empty() || reason(span.review));
        const std::int64_t s = std::clamp<std::int64_t>(span.start, 0, n);
        const std::int64_t e = std::clamp<std::int64_t>(span.end, s, n);
        fits = fits && s == span.start && e == span.end && (span.review.empty() ? s < e : true);
        span.start = s;
        span.end = e;
        if (fits && span.review.empty()) fits = span.base == core::ruby::slice(line.text, s, e) && s >= drawn_end;
        if (span.base.empty() && counted) span.base = core::ruby::slice(line.text, s, e);  // (no base given: the text there)
        if (!fits) {
            if (!loose[i]) repair(at_index(at, i), "this ruby does not fit the line's text (outside it, its base not the text there, or over "
                                                   "another): read as needing review");
            if (span.review.empty() || !reason(span.review)) span.review = "edited";
        } else if (span.review.empty()) {
            drawn_end = e;
        }
        sorted.push_back(std::move(span));
    }
    line.ruby_runs = core::ruby::runs_of(sorted);
    line.ruby_spans = std::move(sorted);
}

core::Stroke Reader::read_stroke(const Json& raw, const std::string& at) {
    if (raw.is_object()) {
        if (raw.contains("xy")) {
            check_keys(raw, kPackedStrokeKeys, at, "stroke");
        } else {
            check_keys(raw, kDictStrokeKeys, at, "stroke");
        }
    }
    return core::coerce_stroke(raw);
}

core::Bytes Reader::read_png(const Json& ref_value, const std::string& at, core::BlobMemo* memo) {
    return read_blob(ref_value, at, memo, ".png", "picture");
}

core::Bytes Reader::read_blob(const Json& ref_value, const std::string& at, core::BlobMemo* memo, std::string_view suffix,
                              std::string_view noun) {
    if (skip_assets_) return nullptr;
    if (!ref_value.is_string() || !AssetStore::is_ref(ref_value.get_ref<const std::string&>())) {
        issue("broken_ref", at, core::py_str(ref_value), "not an asset ref: " + core::py_repr(ref_value));
        return nullptr;
    }
    const std::string& ref = ref_value.get_ref<const std::string&>();
    if (options_.cache) {
        if (const auto it = options_.cache->pictures.find(ref); it != options_.cache->pictures.end()) {
            if (memo != nullptr && options_.verify_hashes) memo->remember(it->second, ref);
            return it->second;
        }
    }
    auto bytes = store_.get_bytes(ref, suffix);
    if (!bytes) {
        issue("missing_asset", at, ref, "the " + std::string(noun) + " " + AssetStore::relpath(ref, suffix) + " is missing");
        return nullptr;
    }
    auto shared = std::make_shared<const std::string>(std::move(*bytes));
    if (options_.verify_hashes) {
        std::string actual = AssetStore::ref(*shared);
        if (actual != ref) {
            issue("hash_mismatch", at, ref,
                  "the " + std::string(noun) + " " + AssetStore::relpath(ref, suffix) + " does not hold the bytes its name says (" +
                      actual + ")");
        } else if (options_.cache) {
            options_.cache->pictures.emplace(ref, shared);
        }
        if (memo != nullptr) memo->remember(shared, std::move(actual));
    }
    return shared;
}


// color-mode@1, color-model@1: the colour model kept under "color" (taken out of the keys written back as they were
// read; a mode of inks or an RGB mode), its ICC profile read and checked. What cannot be read is reported (the book
// opens read-only) and is not taken as a mode: the page is never drawn in another space or with another profile, nor
// written without its mode.
core::ColorModel Reader::read_color(Json& extra, const std::string& at) {
    const auto it = extra.find("color");
    if (it == extra.end()) return {};
    const Json raw = *it;
    extra.erase(it);
    if (raw.is_null()) return {};
    const std::string here = at_key(at, "color");
    core::ColorModel model;
    try {
        model = core::color_model_from_json(raw);
    } catch (const core::Error& error) {
        issue("broken_value", here, {}, error.what());
        extra["color"] = raw;  // (written back as it was: the book is read-only)
        return {};
    }
    if (model.inks && model.inks->space != core::InkSpace::Lab && !model.inks->profile.empty()) {
        // (a multichannel page's is the profile of the mode it came from: CMYK, or grey for grey and duotone)
        const bool cmyk = model.inks->space == core::InkSpace::Cmyk || (model.inks->space == core::InkSpace::Multi && model.inks->from == "cmyk");
        model.inks->icc = read_profile(model.inks->profile, cmyk ? core::ProfileSpace::Cmyk : core::ProfileSpace::Gray, at_key(here, "profile"));
    }
    if (model.rgb && !model.rgb->profile.empty()) model.rgb->icc = read_profile(model.rgb->profile, core::ProfileSpace::Rgb, at_key(here, "profile"));
    return model;
}

// An ICC profile of the book by its ref, read once, hashed and checked for its space (null when it cannot be used: the
// problem reported). A built-in profile's bytes are known by their ref: a book without its file takes them.
core::Bytes Reader::read_profile(const std::string& ref, core::ProfileSpace space, const std::string& at_profile) {
    const std::string key = ref + ":" + std::string(core::to_string(space));
    if (const auto known = profiles_.find(key); known != profiles_.end()) return known->second;
    core::Bytes icc;
    // (read for a page whose pictures are not read yet too: it is small, and the page is drawn with it when it is read)
    auto bytes = store_.get_bytes(ref, core::kProfileSuffix, core::kProfileMaxBytes + 1);
    const core::BuiltinProfile* builtin = core::builtin_profile_by_ref(ref);
    if (!bytes && builtin != nullptr && builtin->bytes) bytes = *builtin->bytes;
    if (!bytes) {
        issue("missing_asset", at_profile, ref, "the ICC profile " + AssetStore::relpath(ref, core::kProfileSuffix) + " is missing");
    } else if (bytes->size() > core::kProfileMaxBytes) {
        issue("broken_asset", at_profile, ref, "the ICC profile " + AssetStore::relpath(ref, core::kProfileSuffix) + " is larger than 16 MiB");
    } else if (AssetStore::ref(*bytes) != ref) {
        issue("hash_mismatch", at_profile, ref, "the ICC profile " + AssetStore::relpath(ref, core::kProfileSuffix) + " does not hold the bytes its name says");
    } else if (const auto why = profile_check() ? profile_check()(*bytes, space) : std::nullopt) {
        issue("broken_asset", at_profile, ref, "the ICC profile " + AssetStore::relpath(ref, core::kProfileSuffix) + " cannot be used: " + *why);
    } else {
        icc = std::make_shared<const std::string>(std::move(*bytes));
    }
    profiles_[key] = icc;
    return icc;
}

// color-mode@1: each paint layer's ink pixels are in its page's space and depth (their header read); none on an RGB
// page; a layer holds one kind of pixels. color-model@1: a precise raster's space is its page's ("srgb", or the page's
// RGB profile).
void Reader::check_ink_rasters(core::Page& page, const Json& raw, const std::string& at) {
    const Json* raw_layers = find(raw, "layers");
    const std::string space = core::color_raster_space(page.rgb);
    for (std::size_t i = 0; i < page.layers.size(); ++i) {
        core::Layer& layer = page.layers[i];
        if (layer.color_raster && raw_layers != nullptr && raw_layers->is_array() && i < raw_layers->size()) {
            const Json* meta = (*raw_layers)[i].is_object() ? find((*raw_layers)[i], "color_raster") : nullptr;
            const Json* said = meta != nullptr && meta->is_object() ? find(*meta, "space") : nullptr;
            if (said == nullptr || *said != Json(space)) {
                issue("broken_asset", at_key(at_index(at_key(at, "layers"), i), "color_raster"), {},
                      "the precise raster's space is not its page's (" + space + ")");
            }
        }
        if (!layer.ink_raster) continue;
        const std::string here = at_key(at_index(at_key(at, "layers"), i), "ink_raster");
        try {
            const core::InkRasterHeader header = core::ink_raster_header(*layer.ink_raster);
            if (!page.color) throw core::Error("value", "an RGB page holds no ink pixels");
            if (header.space != page.color->space || header.depth != page.color->depth ||
                (header.space == core::InkSpace::Multi && header.planes != page.color->plates.size())) {
                throw core::Error("value", "the pixels are not in the page's colour mode");
            }
            if ((layer.raster_png && !layer.raster_png->empty()) || layer.color_raster) {
                throw core::Error("value", "a layer holds one kind of pixels at most");
            }
        } catch (const core::Error& error) {
            issue("broken_asset", here, {}, error.what());
        }
    }
}

// channels@1: the page's alpha and spot channels kept under "channels" (taken out of the keys written back as they were
// read), each one's raster read and checked (a mask at the page's depth). What cannot be read is reported (the book
// opens read-only) and is kept as it was read: the page is never written without its channels.
void Reader::read_channels(core::Page& page, const std::string& at) {
    const auto it = page.extra.find("channels");
    if (it == page.extra.end()) return;
    const Json raw = *it;
    const std::string here = at_key(at, "channels");
    std::vector<std::string> refs;
    try {
        page.channels = core::channels_from_json(raw, refs);
    } catch (const core::Error& error) {
        issue("broken_value", here, {}, error.what());
        return;  // (left in the keys written back as they were: the book is read-only)
    }
    page.extra.erase("channels");
    const int depth = core::page_depth(page);
    for (std::size_t i = 0; i < page.channels.size(); ++i) {
        if (refs[i].empty()) continue;
        core::Channel& channel = page.channels[i];
        const std::string at_raster = at_key(at_index(here, i), "raster");
        channel.raster = read_blob(Json(refs[i]), at_raster, &channel.memo, core::kInkRasterSuffix, "channel raster");
        if (!channel.raster) continue;
        try {
            const core::InkRasterHeader header = core::ink_raster_header(*channel.raster);
            if (header.space != core::InkSpace::Mask) throw core::Error("value", "the channel's raster is not a mask");
            if (header.depth != depth) throw core::Error("value", "the channel's raster is not at the page's depth");
        } catch (const core::Error& error) {
            issue("broken_asset", at_raster, refs[i], error.what());
        }
    }
}

core::Bytes Reader::read_legacy_raster(const std::string& relpath, const std::string& at) {
    // io._attach_legacy_rasters: a v2 layer's picture under pages/NNN/. Python reads any path it is given; here it
    // must stay inside the book.
    if (skip_assets_) return nullptr;
    const fs::path rel = path_from_utf8(relpath);
    bool safe = !relpath.empty() && rel.is_relative() && !rel.has_root_name() && !rel.has_root_directory() &&
                relpath.find('\\') == std::string::npos;
    for (const auto& part : rel) {
        if (part == "..") safe = false;
    }
    if (!safe) {
        issue("broken_ref", at, relpath, "the picture path " + core::py_repr_str(relpath) + " leaves the book; not read");
        return nullptr;
    }
    const fs::path full = dir_ / rel;
    std::error_code ec;
    if (!fs::is_regular_file(full, ec)) {
        issue("missing_asset", at, relpath, "the picture " + relpath + " is missing");
        return nullptr;
    }
    return std::make_shared<const std::string>(read_file(full));
}

core::StrokeListPtr Reader::read_strokes_blob(const Json& ref_value, const std::string& at) {
    if (skip_assets_) return nullptr;
    if (!ref_value.is_string() || !AssetStore::is_ref(ref_value.get_ref<const std::string&>())) {
        issue("broken_ref", at, core::py_str(ref_value), "not an asset ref: " + core::py_repr(ref_value));
        return nullptr;
    }
    const std::string& ref = ref_value.get_ref<const std::string&>();
    if (auto it = blobs_.find(ref); it != blobs_.end()) return it->second;
    if (options_.cache) {
        if (const auto it = options_.cache->strokes.find(ref); it != options_.cache->strokes.end()) {
            blobs_.emplace(ref, it->second);
            return it->second;
        }
    }
    const auto bytes = store_.get_bytes(ref, ".strokes.json");
    if (!bytes) {
        issue("missing_asset", at, ref, "the strokes " + AssetStore::relpath(ref, ".strokes.json") + " are missing");
        return nullptr;
    }
    bool verified = false;
    if (options_.verify_hashes) {
        const std::string actual = AssetStore::ref(*bytes);
        if (actual != ref) {
            issue("hash_mismatch", at, ref,
                  "the strokes " + AssetStore::relpath(ref, ".strokes.json") + " do not hold the bytes their name says (" +
                      actual + ")");
        } else {
            verified = true;
        }
    }
    std::vector<core::StrokePtr> items;
    const std::size_t issues_before = report_.issues.size();
    try {
        core::ParseRepairs repairs;
        core::ParseOptions parse;
        parse.bytes = true;
        const Json list = core::parse_python_json(*bytes, &repairs, parse);
        if (!repairs.nonfinite.empty() || !repairs.inexact.empty()) {
            issue("broken_asset", at, ref, "the strokes hold NaN, Infinity or an integer beyond 64 bits");
        }
        const Json strokes = iterable(list, at);
        for (std::size_t i = 0; i < strokes.size(); ++i) {
            items.push_back(std::make_shared<const core::Stroke>(read_stroke(strokes[i], at)));
        }
    } catch (const core::Error& error) {
        report_.issues.resize(issues_before);
        issue("broken_asset", at, ref,
              "the strokes " + AssetStore::relpath(ref, ".strokes.json") + " cannot be read: " + error.what());
        return nullptr;
    }
    auto list = core::make_strokes(std::move(items), ref);
    blobs_.emplace(ref, list);
    if (options_.cache && verified && report_.issues.size() == issues_before) options_.cache->strokes.emplace(ref, list);
    return list;
}

core::Layer Reader::read_layer(const Json& data, const std::string& at) {
    if (!data.is_object()) format_error(at, "a layer must be an object, not " + core::py_repr(data));
    const Json* role_value = find(data, "role");
    if (role_value == nullptr) format_error(at, "missing key 'role'");
    const auto role = role_value->is_string() ? core::layer_role_from(role_value->get<std::string>()) : std::nullopt;
    if (!role) format_error(at_key(at, "role"), core::py_repr(*role_value) + " is not a valid LayerRole");

    // _layer_fields
    core::Layer layer;
    if (const Json* id = find(data, "id"); id && core::py_truthy(*id)) {
        layer.id = asis_str(data, "id", {}, at);
    } else {
        layer.id = core::new_id();
    }
    layer.role = *role;
    const Json kind_value = find(data, "kind") ? *find(data, "kind") : Json("strokes");
    const auto kind = kind_value.is_string() ? core::layer_kind_from(kind_value.get<std::string>()) : std::nullopt;
    if (!kind) format_error(at_key(at, "kind"), core::py_repr(kind_value) + " is not a valid LayerKind");
    layer.kind = *kind;
    if (const Json* m = find(data, "color_raster"); m && !skip_assets_) {
        const auto here = at_key(at, "color_raster");
        std::string ref;
        try {
            if (m->is_object() && m->contains("tiles")) {  // (saved in tiles: each its own asset)
                if (!(*m)["tiles"].is_array()) throw core::Error("format", "color raster tiles must be a list of assets");
                for (const Json& tile : (*m)["tiles"]) {
                    if (!tile.is_string()) throw core::Error("format", "color raster tiles must be a list of assets");
                    ref += tile.get<std::string>() + ";";
                }
                const auto cached = color_blobs_.find(ref);
                if (cached != color_blobs_.end()) {
                    core::check_tiled_metadata(core::ColorRasterView(*cached->second), *m);
                    layer.color_raster = cached->second;
                } else {
                    const auto dimension = [&](const char* key) {
                        if (!(*m).contains(key) || !(*m)[key].is_number_integer() || (*m)[key].get<std::int64_t>() < 1)
                            throw core::Error("format", "invalid color raster size");
                        return static_cast<std::uint64_t>((*m)[key].get<std::int64_t>());
                    };
                    const auto w = dimension("width"), h = dimension("height");
                    if (!w || !h || w > core::kColorRasterMaxPixels || h > core::kColorRasterMaxPixels / w ||
                        !(*m).contains("precision") || !(*m)["precision"].is_string())
                        throw core::Error("format", "invalid color raster size");
                    const auto across = (w + core::kColorTile - 1) / core::kColorTile, down = (h + core::kColorTile - 1) / core::kColorTile;
                    if ((*m)["tiles"].size() != across * down) throw core::Error("format", "color raster tiles do not cover it");
                    const std::string precision = (*m)["precision"].get<std::string>();
                    const std::size_t sample = precision == "f32" ? 4 : 2;
                    if (16 + w * h * 4 * sample > core::kColorRasterBookBytes - color_bytes_)
                        throw core::Error("format", "invalid or oversized high-precision color raster");
                    auto bytes = core::join_color_tiles(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), precision, [&](std::size_t i) {
                        const std::string tile_ref = (*m)["tiles"][i].get<std::string>();
                        auto tile = store_.get_bytes(tile_ref, core::kColorRasterSuffix, 16 + std::size_t(core::kColorTile) * core::kColorTile * 16);
                        if (!tile || AssetStore::ref(*tile) != tile_ref) throw core::Error("format", "color raster hash mismatch");
                        return std::move(*tile);
                    });
                    core::check_tiled_metadata(core::ColorRasterView(bytes), *m);
                    layer.color_raster = std::make_shared<const std::string>(std::move(bytes));
                    color_bytes_ += layer.color_raster->size();
                    color_blobs_.emplace(ref, layer.color_raster);
                }
            } else {
            if (!m->is_object() || !m->contains("asset") || !(*m)["asset"].is_string())
                throw core::Error("format", "color raster metadata must name an asset");
            ref = (*m)["asset"].get<std::string>();
            const auto cached = color_blobs_.find(ref);
            if (cached != color_blobs_.end()) {
                // Sharing bytes must not make a later layer's metadata trusted.
                core::ColorRasterView(*cached->second).check_metadata(*m);
                layer.color_raster = cached->second;
            } else {
                const auto maximum = std::min<std::size_t>(16 + core::kColorRasterMaxPixels*16,
                                                           core::kColorRasterBookBytes-color_bytes_);
                auto bytes = store_.get_bytes(ref, core::kColorRasterSuffix, maximum);
                if (!bytes || AssetStore::ref(*bytes) != ref) throw core::Error("format", "color raster hash mismatch");
                core::ColorRasterView(*bytes).check_metadata(*m);
                layer.color_raster = std::make_shared<const std::string>(std::move(*bytes));
                color_bytes_ += layer.color_raster->size();
                color_blobs_.emplace(ref, layer.color_raster);
            }
            }
        } catch (const core::Error& error) {
            issue("broken_asset", here, ref, error.what());
        }
    }
    layer.visible = asis_bool(data, "visible", true, at);
    layer.exportable = asis_bool(data, "exportable", *role != core::LayerRole::Name && *role != core::LayerRole::Draft, at);
    {
        const Json inline_strokes = items_at(data, "strokes", at);
        std::vector<core::StrokePtr> items;
        for (std::size_t i = 0; i < inline_strokes.size(); ++i) {
            items.push_back(std::make_shared<const core::Stroke>(
                read_stroke(inline_strokes[i], at_index(at_key(at, "strokes"), i))));
        }
        layer.strokes = core::make_strokes(std::move(items));
    }
    layer.raster_relpath = asis_opt_str(data, "raster_relpath", at);
    if (const Json* rgb = find(data, "fill_rgb"); rgb && core::py_truthy(*rgb)) {
        layer.fill_rgb = numbers_of(*rgb, at_key(at, "fill_rgb"));
    }
    layer.lpi = asis_opt_num(data, "lpi", at);
    layer.density = asis_opt_num(data, "density", at);
    if (const Json* region = find(data, "region"); region && core::py_truthy(*region)) {
        layer.region = points_of(*region, at_key(at, "region"));
    }
    layer.opacity = to_float(data, "opacity", 1.0, at);
    layer.material_id = asis_opt_str(data, "material_id", at);
    layer.angle = to_float(data, "angle", 45.0, at);
    layer.title = to_str_or(data, "title", "");
    layer.blend = to_str_or(data, "blend", "normal");
    // (groups@1, PC5 I-b: a folder drawn as a group — one on another layer, or a blend pass_through elsewhere, the book
    // read-only: core::validate_groups below)
    if (const Json* group = find(data, "group"); group != nullptr && !group->is_null()) {
        if (group->is_boolean()) {
            layer.group = group->get<bool>();
        } else {
            issue("broken_value", at_key(at, "group"), {}, "a layer's group must be true or false");
        }
    }
    layer.clip = to_bool(data, "clip", false);
    layer.lock_alpha = to_bool(data, "lock_alpha", false);
    layer.locked = to_bool(data, "locked", false);
    layer.panel_clip = to_bool(data, "panel_clip", true);
    layer.panel_each = to_bool(data, "panel_each", false);
    layer.above_frames = to_bool(data, "above_frames", false);
    layer.tone = dict_if_truthy(data, "tone");
    // (any value, as Python's _layer_from_dict keeps it: set_layer stores the op's "parent" as it is given)
    if (const Json* parent = find(data, "parent_id")) layer.parent_id = *parent;
    if (const Json* color = find(data, "color"); color && core::py_truthy(*color)) {
        auto values = ints_of(*color, at_key(at, "color"));
        if (values.size() > 3) values.resize(3);
        layer.color = std::move(values);
    }
    layer.reference = to_bool(data, "reference", false);
    layer.fill = dict_if_dict(data, "fill");
    layer.adjust = dict_if_dict(data, "adjust");
    if (layer.adjust) read_lut(*layer.adjust, at_key(at, "adjust"));
    layer.effect = dict_if_dict(data, "effect");
    // (layer-styles@1, PC4 E6: its style as the writer writes it — in its normal form —; one that is not, the book
    // read-only: core::validate_layer_styles below)
    if (const Json* style = find(data, "style"); style != nullptr && !style->is_null()) {
        // (a snapshot of the history holds its keys sorted: in the order the writer writes them again)
        layer.style = core::layer_style_normal(*style) ? core::layer_style_spec(*style) : *style;
    }
    layer.color_prints = to_bool(data, "color_prints", false);
    layer.screen = dict_if_dict(data, "screen");
    layer.source = dict_if_dict(data, "source");

    const bool placed = layer.kind == core::LayerKind::Placed;
    if (placed) {
        layer.asset = asis_opt_str(data, "asset", at);
        layer.frame_id = asis_opt_str(data, "frame_id", at);
        if (const Json* placement = find(data, "placement_mm"); placement && core::py_truthy(*placement)) {
            layer.placement_mm = read_rect(*placement, at_key(at, "placement_mm"));
        }
        layer.fit = truthy_at(data, "fit") ? asis_str(data, "fit", "cover", at) : "cover";
        layer.clip_to = truthy_at(data, "clip_to") ? asis_str(data, "clip_to", "frame", at) : "frame";
        layer.source = asis_json(data, "source");
        layer.finish = asis_json(data, "finish");
    }
    const bool smart = layer.kind == core::LayerKind::Smart;
    if (smart) {  // smart-objects@1: its panel and finish as a placed picture's, its settings (core::smart::validate_smart)
        layer.frame_id = asis_opt_str(data, "frame_id", at);
        layer.clip_to = truthy_at(data, "clip_to") ? asis_str(data, "clip_to", "frame", at) : "frame";
        layer.finish = asis_json(data, "finish");
    }
    if (const Json* settings = find(data, "smart")) layer.smart = *settings;  // (on another kind: refused by validate_smart)
    if (smart && layer.smart && layer.smart->is_object()) {  // (PC3 A2: its filter mask, a PNG of the book's assets)
        const Json* mask = find(*layer.smart, "filter_mask");
        const Json* asset = mask != nullptr && mask->is_object() ? find(*mask, "asset") : nullptr;
        if (asset != nullptr && asset->is_string() && AssetStore::is_ref(asset->get<std::string>()) && !dir_.empty() &&
            !store_.has(asset->get<std::string>(), ".png")) {
            issue("missing_asset", at_key(at_key(at_key(at, "smart"), "filter_mask"), "asset"), asset->get<std::string>(),
                  "the smart object's filter mask " + AssetStore::relpath(asset->get<std::string>(), ".png") + " is missing");
        }
        // (PC5 J-f, plugin-filters@1: the pictures its plugin filters keep)
        if (const Json* filters = find(*layer.smart, "filters"); filters != nullptr && filters->is_array() && !dir_.empty()) {
            for (std::size_t k = 0; k < filters->size(); ++k) {
                const Json& f = (*filters)[k];
                const Json* kept = f.is_object() ? find(f, "kept") : nullptr;
                const Json* ref = kept != nullptr && kept->is_object() ? find(*kept, "asset") : nullptr;
                const Json* suffix = kept != nullptr && kept->is_object() ? find(*kept, "suffix") : nullptr;
                if (ref == nullptr || !ref->is_string() || suffix == nullptr || !suffix->is_string() || !AssetStore::is_ref(ref->get<std::string>())) continue;
                if (store_.has(ref->get<std::string>(), suffix->get<std::string>())) continue;
                issue("missing_asset", at_key(at_key(at, "smart"), "filters"), ref->get<std::string>(),
                      "the picture a plugin filter keeps " + AssetStore::relpath(ref->get<std::string>(), suffix->get<std::string>()) + " is missing");
            }
        }
        // (PC3 A3: a PSD's placed layer block and Photoshop's picture of it)
        const Json* psd = find(*layer.smart, "psd");
        if (psd != nullptr && psd->is_object() && !dir_.empty()) {
            const std::string here = at_key(at_key(at, "smart"), "psd");
            const auto check = [&](const Json* ref, std::string_view suffix, const std::string& where, const std::string& noun) {
                if (ref == nullptr || !ref->is_string() || !AssetStore::is_ref(ref->get<std::string>()) || store_.has(ref->get<std::string>(), suffix)) return;
                issue("missing_asset", where, ref->get<std::string>(), noun + " " + AssetStore::relpath(ref->get<std::string>(), suffix) + " is missing");
            };
            check(find(*psd, "raw"), ".bin", at_key(here, "raw"), "the smart object's PSD block");
            if (const Json* shown = find(*psd, "shown"); shown != nullptr && shown->is_object()) {
                check(find(*shown, "asset"), ".png", at_key(at_key(here, "shown"), "asset"), "the smart object's PSD picture");
                check(find(*shown, "ink_raster"), core::kInkRasterSuffix, at_key(at_key(here, "shown"), "ink_raster"), "the smart object's PSD picture");
            }
        }
    }
    if (const Json* mask = find(data, "mask"); mask && core::py_truthy(*mask)) {
        const std::string here = at_key(at, "mask");
        if (!mask->is_object()) format_error(here, "a mask must be an object, not " + core::py_repr(*mask));
        if (const Json* asset = find(*mask, "asset"); asset && core::py_truthy(*asset)) {
            core::Mask m;
            auto png = read_png(*asset, at_key(here, "asset"), &m.memo);
            if (png && !png->empty()) {
                m.png = std::move(png);
                m.enabled = to_bool(*mask, "enabled", true);
                // (masks@1, PC3: linked, density, feather_mm — one not well formed: the book opens read-only)
                try {
                    core::read_mask_settings(*mask, m);
                } catch (const core::Error& error) {
                    issue("broken_value", here, {}, error.what());
                }
                layer.mask = std::move(m);
            }
        }
        check_keys(*mask, kMaskKeys, here, "mask");
    }
    read_layer_vectors(layer, data, at);  // (PC3: vector@1's vector mask, transform@1's link and position lock)
    read_layer_files(layer, data, at);    // (PC4: psd-keep@1's kept blocks)
    check_keys(data, kLayerKeys, at, "layer");
    if (layer.kind != core::LayerKind::Type && find(data, "type") != nullptr) {  // (type@1: a type layer's record only)
        issue("unknown_key", at_key(at, "type"), {}, "a " + std::string(core::to_string(layer.kind)) + " layer's type is not written back");
    }
    if (!placed && !smart) {
        for (const auto& key : kPlacedOnlyKeys) {
            if (find(data, key) != nullptr) {
                issue("unknown_key", at_key(at, key), {},
                      "the key " + core::py_repr_str(key) + " is read only for placed layers; this " +
                          std::string(core::to_string(layer.kind)) + " layer's would not be written back");
            }
        }
    }
    if (placed) {
        // A placed layer keeps only its picture's ref and mask: Python drops its strokes, patches and raster on
        // saving (and reads its strokes all the same).
        for (const auto* key : {"strokes", "patches", "strokes_blob", "raster_relpath"}) {
            if (truthy_at(data, key)) {
                issue("unknown_key", at_key(at, key), {},
                      "a placed layer's " + std::string(key) + " is not written back (Python drops it too)");
            }
        }
        return layer;
    }
    if (smart) {  // (smart-objects@1: a smart object holds no pixels or lines of its own)
        for (const auto* key : {"strokes", "patches", "strokes_blob", "raster_relpath", "asset", "ink_raster", "placement_mm", "fit"}) {
            if (truthy_at(data, key)) {
                issue("unknown_key", at_key(at, key), {}, "a smart object's " + std::string(key) + " is not written back");
            }
        }
        return layer;
    }
    if (layer.kind == core::LayerKind::Type) {  // (type@1, PC5 G-0: its record, read as a line's; no pixels or lines of its own)
        const std::string here = at_key(at, "type");
        const Json* record = find(data, "type");
        if (record == nullptr || !record->is_object()) {
            issue("broken_value", here, {}, "a type layer's type must be its record (an object)");
        } else {
            for (const char* key : {"id", "page_index", "speaker", "frame_id"}) {
                if (find(*record, key) != nullptr) issue("unknown_key", at_key(here, key), {}, "a type layer's record has no " + std::string(key) + ": not written back");
            }
            Json as_line = *record;
            as_line["id"] = layer.id;
            as_line["page_index"] = 0;
            layer.type = core::type_text::shared_record(core::type_text::record_of(read_line(as_line, here)));
        }
        for (const auto* key : {"strokes", "patches", "strokes_blob", "raster_relpath", "asset", "ink_raster", "color_raster", "shapes_blob"}) {
            if (truthy_at(data, key)) issue("unknown_key", at_key(at, key), {}, "a type layer's " + std::string(key) + " is not written back");
        }
        return layer;
    }

    bool from_asset = false;
    if (const Json* asset = find(data, "asset"); asset && core::py_truthy(*asset)) {
        from_asset = true;
        if (asset->is_string() && AssetStore::is_ref(asset->get_ref<const std::string&>())) {
            layer.raster_relpath = AssetStore::relpath(asset->get_ref<const std::string&>(), ".png");
        }
        layer.raster_png = read_png(*asset, at_key(at, "asset"), &layer.raster_memo);
    }
    if (!from_asset && !layer.raster_png && layer.raster_relpath) {
        layer.raster_png = read_legacy_raster(*layer.raster_relpath, at_key(at, "raster_relpath"));
    }
    if (const Json* ink = find(data, "ink_raster"); ink && !ink->is_null()) {  // color-mode@1 (checked with its page)
        layer.ink_raster = read_blob(*ink, at_key(at, "ink_raster"), &layer.ink_memo, core::kInkRasterSuffix, "ink raster");
    }
    if (const Json* patches = find(data, "patches"); patches && core::py_truthy(*patches)) {
        const std::string here = at_key(at, "patches");
        const Json items = iterable(*patches, here);
        for (std::size_t i = 0; i < items.size(); ++i) {
            const Json& patch = items[i];
            const std::string patch_at = at_index(here, i);
            if (!patch.is_object()) format_error(patch_at, "a patch must be an object, not " + core::py_repr(patch));
            core::Patch item;
            for (const auto& [key, value] : patch.items()) {
                if (key == "asset") continue;
                if (key == "png") {
                    repair(at_key(patch_at, "png"), "a patch's picture belongs in assets/; the inline \"png\" is dropped");
                    continue;
                }
                item.attrs[key] = value;
            }
            if (const Json* asset = find(patch, "asset"); asset && core::py_truthy(*asset)) {
                item.png = read_png(*asset, at_key(patch_at, "asset"), &item.memo);
                if (asset->is_string()) item.asset = asset->get<std::string>();
            }
            layer.patches.push_back(std::move(item));
        }
    }
    if (const Json* blob = find(data, "strokes_blob"); blob && core::py_truthy(*blob)) {
        if (auto list = read_strokes_blob(*blob, at_key(at, "strokes_blob"))) layer.strokes = std::move(list);
    }
    // (pen-shapes@1, PC3: a pen layer's shape parts, assets/<ab>/<64 hex>.shapes.json)
    if (const Json* blob = find(data, "shapes_blob"); blob && !blob->is_null()) {
        if (auto list = read_shapes_blob(*blob, at_key(at, "shapes_blob"))) layer.shapes = std::move(list);
    }
    return layer;
}

// PC3 (vector@1, transform@1): a layer's vector mask, its link group and its position lock. One not well formed is
// reported (the book opens read-only: it is never written without it).
void Reader::read_layer_vectors(core::Layer& layer, const Json& data, const std::string& at) {
    if (const Json* mask = find(data, "vector_mask"); mask && !mask->is_null()) {
        try {
            layer.vector_mask = core::vector::vector_mask_from_json(*mask);
        } catch (const core::Error& error) {
            issue("broken_value", at_key(at, "vector_mask"), {}, error.what());
        }
    }
    if (const Json* link = find(data, "link"); link && !link->is_null()) {
        if (link->is_string() && !link->get_ref<const std::string&>().empty() && link->get_ref<const std::string&>().size() <= 64) {
            layer.link = link->get<std::string>();
        } else {
            issue("broken_value", at_key(at, "link"), {}, "a layer's link must be text (1..64 bytes)");
        }
    }
    if (const Json* lock = find(data, "lock_position"); lock && !lock->is_null()) {
        if (lock->is_boolean()) {
            layer.lock_position = lock->get<bool>();
        } else {
            issue("broken_value", at_key(at, "lock_position"), {}, "a layer's lock_position must be true or false");
        }
    }
    // (PC5 I-a, layer-locks@1: すべてをロック and the artboards' auto-nesting lock; blend-channels@1: the channels it blends)
    for (const auto& [key, flag] : {std::pair<const char*, bool*>{"lock_all", &layer.lock_all}, {"lock_nest", &layer.lock_nest}}) {
        if (const Json* lock = find(data, key); lock && !lock->is_null()) {
            if (lock->is_boolean()) {
                *flag = lock->get<bool>();
            } else {
                issue("broken_value", at_key(at, key), {}, std::string("a layer's ") + key + " must be true or false");
            }
        }
    }
    if (const Json* channels = find(data, "blend_channels"); channels && !channels->is_null()) {
        const bool flags = channels->is_array() && !channels->empty() && channels->size() <= 4 &&
                           std::all_of(channels->begin(), channels->end(), [](const Json& c) { return c.is_boolean(); });
        if (flags) {
            for (const Json& c : *channels) layer.blend_channels.push_back(c.get<bool>());
        } else {
            issue("broken_value", at_key(at, "blend_channels"), {}, "a layer's blend_channels must be 1 to 4 flags (true or false)");
        }
    }
}

// pen-shapes@1 (PC3): a pen layer's shape parts, read and checked once per asset in a load (as the strokes are).
core::vector::ShapeListPtr Reader::read_shapes_blob(const Json& ref_value, const std::string& at) {
    const core::Bytes bytes = read_blob(ref_value, at, nullptr, core::vector::kShapesSuffix, "shapes");
    if (!bytes) return nullptr;
    const std::string& ref = ref_value.get_ref<const std::string&>();
    if (const auto it = shape_blobs_.find(ref); it != shape_blobs_.end()) return it->second;
    try {
        auto list = core::vector::make_shapes(core::vector::shapes_from_blob(*bytes), ref);
        shape_blobs_.emplace(ref, list);
        return list;
    } catch (const core::Error& error) {
        issue("broken_asset", at, ref, std::string("the shapes ") + AssetStore::relpath(ref, core::vector::kShapesSuffix) + " cannot be read: " + error.what());
        return nullptr;
    }
}

// PC3 (vector@1, page-spec@1): the page's saved paths, work path and clipping path, and its own paper, kept under
// "paths", "work_path", "clipping_path" and "native_spec" (taken out of the keys written back as they were read). What
// cannot be read is reported (the book opens read-only) and is kept as it was read: the page is never written without it.
void Reader::read_page_vectors(core::Page& page, const std::string& at) {
    const auto take = [&](const char* key, const auto& read) {
        const auto it = page.extra.find(key);
        if (it == page.extra.end()) return;
        try {
            read(*it);
        } catch (const core::Error& error) {
            issue("broken_value", at_key(at, key), {}, error.what());
            return;  // (left in the keys written back as they were: the book is read-only)
        }
        page.extra.erase(key);
    };
    take("paths", [&](const Json& raw) { page.paths = core::vector::paths_from_json(raw); });
    take("work_path", [&](const Json& raw) {
        if (!raw.is_null()) page.work_path = core::vector::path_from_json(raw);
    });
    take("clipping_path", [&](const Json& raw) {
        if (!raw.is_null()) page.clipping_path = core::vector::clipping_from_json(raw);
    });
    take("native_spec", [&](const Json& raw) {
        if (!raw.is_object()) throw core::Error("value", "a page's native_spec must be an object");
        Json spec = raw;
        std::optional<std::pair<double, double>> origin;
        if (const auto o = spec.find("trim_origin_mm"); o != spec.end()) {
            if (!o->is_array() || o->size() != 2 || !(*o)[0].is_number() || !(*o)[1].is_number())
                throw core::Error("value", "a page's trim_origin_mm must be [x, y]");
            origin = std::make_pair((*o)[0].get<double>(), (*o)[1].get<double>());
            spec.erase("trim_origin_mm");
        }
        const std::size_t before = report_.issues.size();
        core::PageSpec own = read_spec(spec);
        if (report_.issues.size() != before) {  // (said once, here, for the page)
            report_.issues.erase(report_.issues.begin() + static_cast<std::ptrdiff_t>(before), report_.issues.end());
            throw core::Error("value", "a page's native_spec is not a paper this build reads");
        }
        own.trim_origin_mm = origin;
        page.spec = std::move(own);
        page.own_spec = true;
    });
}

core::Document Reader::migrate(const Json& payload) {
    if (!payload.is_object()) format_error("", "project.json must hold an object, not " + core::py_repr(payload));

    // The version: an int (Python: a bool is one too) no newer than this build.
    const std::int64_t version = project_version(payload);
    report_.source_version = static_cast<int>(version);

    const Json* spec_raw = find(payload, "spec");
    if (spec_raw == nullptr) format_error("", "missing key 'spec'");
    const core::PageSpec spec = read_spec(*spec_raw);
    const Json binding_value = find(payload, "binding") ? *find(payload, "binding") : Json("right");
    const auto binding = binding_value.is_string() ? core::binding_from(binding_value.get<std::string>()) : std::nullopt;
    if (!binding) format_error("/binding", core::py_repr(binding_value) + " is not a valid Binding");

    // (fukidashi@1: the generation of the balloons' geometry. None: a book of before, brought to this build's as it is
    // read. A whole number in any form JSON writes it — 2, 2.0 — is what the book says; 1 is a book of before. Anything
    // else cannot be read: the book opens read-only, and nothing of it is grown — a book that may say 2 is never
    // grown again)
    std::int64_t balloon_geometry = 1;
    if (const Json* generation = find(payload, "balloon_geometry"); generation != nullptr && !generation->is_null()) {
        bool read = false;
        if (generation->is_number_integer() || generation->is_number_unsigned()) {
            balloon_geometry = generation->get<std::int64_t>();
            read = balloon_geometry >= 1;
        } else if (generation->is_number_float()) {
            const double value = generation->get<double>();
            if (value >= 1 && value <= 1e6 && value == std::floor(value)) {
                balloon_geometry = static_cast<std::int64_t>(value);
                read = true;
            }
        }
        if (!read) {
            issue("broken_value", "/balloon_geometry", {}, "the book's balloon_geometry must be a whole number from 1, not " + core::py_repr(*generation));
            balloon_geometry = core::kBalloonGeometry;
        }
    }
    grow_ovals_ = balloon_geometry < core::kBalloonGeometry;

    std::vector<core::StoryLine> story;
    {
        const Json lines = items_at(payload, "story", "");
        for (std::size_t i = 0; i < lines.size(); ++i) story.push_back(read_line(lines[i], at_index("/story", i)));
    }
    const bool had_story = !story.empty();
    std::vector<core::StoryLine> page_texts;

    const Json* pages_raw = find(payload, "pages");
    if (pages_raw == nullptr) format_error("", "missing key 'pages'");
    const Json pages = iterable(*pages_raw, "/pages");
    std::vector<core::PagePtr> page_list;
    std::vector<core::PagePtr> deferred;
    for (std::size_t p = 0; p < pages.size(); ++p) {
        const Json& raw = pages[p];
        const std::string at = at_index("/pages", p);
        skip_assets_ = options_.assets_of_page && *options_.assets_of_page != p;
        if (!raw.is_object()) format_error(at, "a page must be an object, not " + core::py_repr(raw));
        core::Page page;
        // Page(id=raw.get("id") or "pg_" + new_id(), art_ok=…, plan=…, index=raw["index"], frames=[…], …)
        if (truthy_at(raw, "id")) {
            page.id = asis_str(raw, "id", {}, at);
        } else {
            page.id = core::new_page_id();
        }
        page.art_ok = to_bool(raw, "art_ok", false);
        page.plan = asis_json(raw, "plan");
        page.index = required_num(raw, "index", at);
        page.spec = spec;
        if (find(raw, "frames") == nullptr) format_error(at, "missing key 'frames'");
        {
            const Json frames = iterable(*find(raw, "frames"), at_key(at, "frames"));
            for (std::size_t i = 0; i < frames.size(); ++i) {
                page.frames.push_back(read_frame(frames[i], at_index(at_key(at, "frames"), i)));
            }
        }
        page.binding = *binding;
        page.note = asis_str(raw, "note", "", at);
        page.name_ok = asis_bool(raw, "name_ok", false, at);
        page.stage = asis_str(raw, "stage", "name", at);
        page.spread_with = asis_opt_num(raw, "spread_with", at);
        page.numero = asis_bool(raw, "numero", true, at);
        page.effects = list_or_empty(raw, "effects");
        page.ruler = asis_json(raw, "ruler");
        page.rulers = list_or_empty(raw, "rulers");
        page.prims = list_or_empty(raw, "prims");
        page.onion_from = asis_opt_num(raw, "onion_from", at);
        page.lt_threshold = asis_opt_num(raw, "lt_threshold", at);
        page.layers = core::default_layers();  // (Page.__post_init__: a page starts with the default layers)

        const Json* fills_raw = find(raw, "fills");
        const Json fills = fills_raw ? *fills_raw : Json::object();
        if (!fills.is_object()) format_error(at_key(at, "fills"), "fills must be an object, not " + core::py_repr(fills));
        for (const auto& [role_name, rgb] : fills.items()) {
            const auto role = core::layer_role_from(role_name);
            if (!role) format_error(at_key(at, "fills"), core::py_repr_str(role_name) + " is not a valid LayerRole");
            page.fills.emplace_back(*role, numbers_of(rgb, at_key(at_key(at, "fills"), role_name)));
        }
        if (truthy_at(raw, "layers")) {
            const Json layers = iterable(*find(raw, "layers"), at_key(at, "layers"));
            page.layers.clear();
            for (std::size_t i = 0; i < layers.size(); ++i) {
                page.layers.push_back(read_layer(layers[i], at_index(at_key(at, "layers"), i)));
            }
        } else {
            // v1: no layers; the name and ink lines are lists of points on the page
            page.layers = core::default_layers();
            for (const auto* key : {"name_strokes", "ink_strokes"}) {
                const std::string here = at_key(at, key);
                const Json strokes = items_at(raw, key, at);
                std::vector<core::StrokePtr> items;
                for (std::size_t i = 0; i < strokes.size(); ++i) {
                    Json points = Json::array();
                    for (const Json& pt : iterable(strokes[i], at_index(here, i))) points.push_back(iterable(pt, here));
                    items.push_back(std::make_shared<const core::Stroke>(core::coerce_stroke(points)));
                }
                const auto role = std::string_view(key) == "name_strokes" ? core::LayerRole::Name : core::LayerRole::Ink;
                page.layer_for(role).strokes = core::make_strokes(std::move(items));
            }
            const auto fills_copy = page.fills;
            for (const auto& [role, rgb] : fills_copy) page.paint(role, rgb);
        }
        if (!had_story) {
            const Json texts = items_at(raw, "texts", at);
            for (std::size_t i = 0; i < texts.size(); ++i) {
                page_texts.push_back(read_line(texts[i], at_index(at_key(at, "texts"), i)));
            }
        }
        for (const auto& [key, value] : raw.items()) {
            if (!in(kPageKeys, key)) page.extra[key] = value;
        }
        if (const Json* cover = find(page.extra, "cover"); cover && cover->is_object()) {
            page.spec = core::spec_for(spec, *cover);
        }
        {
            core::ColorModel model = read_color(page.extra, at);
            page.color = std::move(model.inks);
            page.rgb = std::move(model.rgb);
        }
        check_ink_rasters(page, raw, at);
        read_channels(page, at);
        read_page_vectors(page, at);
        read_page_files(page, at);
        read_page_production(page, at);  // (PC5 J-0)
        read_page_artboard(page, at);     // (PC5 I-c)
        read_page_pixel_aspect(page, at);  // (PC5 H-f)
        page_list.push_back(std::make_shared<core::Page>(std::move(page)));
        if (skip_assets_) deferred.push_back(page_list.back());
    }
    skip_assets_ = false;
    if (!had_story) story = std::move(page_texts);
    auto smart_contents = read_smart_contents(payload, *binding);  // (smart-objects@1)

    core::Document doc;
    const Json* title = find(payload, "title");
    if (title == nullptr) format_error("", "missing key 'title'");
    doc.title = asis_str(payload, "title", {}, "");
    doc.episode = required_num(payload, "episode", "");
    doc.spec = spec;
    doc.binding = *binding;
    doc.pages = std::move(page_list);
    doc.deferred = std::move(deferred);
    doc.smart_contents = std::move(smart_contents);
    doc.luts = std::move(luts_);
    doc.story = std::move(story);
    doc.tickets = list_or_empty(payload, "tickets");
    doc.autosave = to_bool(payload, "autosave", false);
    doc.font_path = to_str_or(payload, "font_path", "");
    doc.page_locks = dict_or_empty(payload, "page_locks");

    if (const Json* brush = find(payload, "brush"); brush && core::py_truthy(*brush)) {
        if (!brush->is_object()) format_error("/brush", "the brush must be an object, not " + core::py_repr(*brush));
        if (truthy_at(*brush, "rgb")) doc.brush_rgb = ints_of(*find(*brush, "rgb"), "/brush/rgb");
        doc.brush_width_mm = to_float(*brush, "width_mm", doc.brush_width_mm, "/brush");
        doc.brush_stabilize = truthy_at(*brush, "stabilize") ? core::py_int(*find(*brush, "stabilize")) : 0;
        doc.brush_taper = to_bool(*brush, "taper", false);
        doc.brush_curve = to_str_or(*brush, "curve", "linear");
        const Json custom = dict_or_empty(*brush, "custom");
        for (const auto& [name, value] : custom.items()) doc.brush_custom[name] = core::py_dict(value);
        check_keys(*brush, kBrushKeys, "/brush", "brush");
        read_papers(doc);
        read_brush_state(*brush, doc);
        read_brush_tips(doc);
    }
    read_patterns(payload, doc);
    // (layer-styles@1, PC4 E6: the book's global light; one that cannot be read, the book read-only)
    if (const Json* light = find(payload, "global_light"); light != nullptr && !light->is_null()) {
        try {
            const std::array<double, 2> values = core::global_light_of(*light);
            if (!core::same_json_unordered(*light, core::global_light_json(values))) throw core::Error("value", "the global light is not as the writer writes it");
            doc.global_light = values;
        } catch (const core::Error& error) {
            issue("broken_value", "/global_light", {}, error.what());
        }
    }
    // (type@1, PC5 G-0: the book's type styles, as the writer writes them: core::type_text::validate_type below)
    if (const Json* styles = find(payload, "type_styles"); styles != nullptr && !styles->is_null()) doc.type_styles = *styles;
    // (variables@1, PC5 I-d: the book's variables, as the writer writes them: core::validate_variables below)
    if (const Json* variables = find(payload, "variables"); variables != nullptr && !variables->is_null()) doc.variables = *variables;
    // (image-assets@1, PC5 I-f: 生成 → 画像アセット, {"image_assets": true} only; anything else, the book read-only)
    if (const Json* generator = find(payload, "generator"); generator != nullptr && !generator->is_null()) {
        try {
            doc.image_assets = core::image_assets_from_json(*generator);
        } catch (const core::Error& error) {
            issue("broken_value", "/generator", {}, error.what());
        }
    }
    doc.nombre = dict_or_empty(payload, "nombre");
    if (const Json* bible = find(payload, "bible"); bible && core::py_truthy(*bible)) {
        if (!bible->is_object()) format_error("/bible", "the bible must be an object, not " + core::py_repr(*bible));
        doc.bible.plot = asis_str(*bible, "plot", "", "/bible");
        doc.bible.characters = list_or_empty(*bible, "characters");
        doc.bible.constraints = list_or_empty(*bible, "constraints");
        check_keys(*bible, kBibleKeys, "/bible", "bible");
    }
    for (const auto& [key, value] : payload.items()) {
        if (!in(kTopKeys, key)) doc.extra[key] = value;
    }
    read_file_info(doc);  // (file-info@1, PC4)
    {
        // (color-model@1: the book's text_gamma, under its colour model; a value that is not one is reported: read-only)
        if (const auto it = doc.extra.find("color"); it != doc.extra.end() && it->is_object() && it->contains("text_gamma")) {
            const Json gamma = (*it)["text_gamma"];
            if (gamma.is_number() && !gamma.is_boolean() && core::is_text_gamma(gamma.get<double>())) {
                doc.text_gamma = gamma.get<double>();
                it->erase("text_gamma");
                // (a book of no colour model of its own: the writer's default RGB one, written for the gamma alone)
                if (*it == core::to_json(core::RgbMode{})) doc.extra.erase(it);
            } else {
                issue("broken_value", "/color/text_gamma", {}, "the book's text_gamma is more than 1 and at most 2.2");
            }
        }
        core::ColorModel model = read_color(doc.extra, "");
        doc.color = std::move(model.inks);
        doc.rgb = std::move(model.rgb);
    }
    doc.revision = truthy_at(payload, "revision") ? core::py_int(*find(payload, "revision")) : 0;
    doc.start_side = asis_opt_str(payload, "start_side", "");
    doc.balloon_geometry = std::max(balloon_geometry, core::kBalloonGeometry);  // (fukidashi@1: grown as read, above)
    doc.strict_gates = to_bool(payload, "strict_gates", false);
    doc.studio = dict_or_empty(payload, "studio");

    // v2 keyed locks by page number; v3 by page id.
    {
        std::unordered_map<std::string, std::string> by_index;
        for (const auto& page : doc.pages) by_index[page->index.repr()] = page->id;
        Json locks = Json::object();
        for (const auto& [key, owner] : doc.page_locks.items()) {
            const auto it = by_index.find(key);
            locks[it != by_index.end() ? it->second : key] = owner;
        }
        doc.page_locks = std::move(locks);
    }

    // v4
    if (const Json* id = find(payload, "book_id"); id && id->is_string() && core::is_book_id(id->get<std::string>())) {
        doc.book_id = id->get<std::string>();
    } else {
        if (version >= 4) repair("/book_id", "no valid book_id (32 hex digits): a new one was made");
        doc.book_id = core::new_book_id();
    }
    if (const Json* features = find(payload, "features"); features && !features->is_null()) {
        if (!features->is_array()) {
            repair("/features", "features must be a list of strings, found " + core::py_repr(*features));
        } else {
            for (std::size_t i = 0; i < features->size(); ++i) {
                const Json& f = (*features)[i];
                if (!f.is_string()) {
                    repair(at_index("/features", i), "a feature must be a string, found " + core::py_repr(f));
                    continue;
                }
                doc.features.push_back(f.get<std::string>());
            }
            std::sort(doc.features.begin(), doc.features.end());
            doc.features.erase(std::unique(doc.features.begin(), doc.features.end()), doc.features.end());
        }
    }
    for (const auto& feature : doc.features) {
        if (!is_known_feature(feature)) {
            issue("unknown_feature", "/features", {}, "this build does not know the feature " + core::py_repr_str(feature));
        }
    }
    try { core::validate_color_document(doc); }
    catch (const core::Error& error) { issue("broken_asset", "/pages", {}, error.what()); }
    // (color-mode@1: what no op may leave on a CMYK or Lab page — an RGB picture, a blend Lab does not composite —
    // opens read-only with its reason, rather than every op and the save failing on it)
    try { core::validate_ink_document(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    try { core::validate_color_model(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    try { core::validate_channels(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (adjustments@1: a correction's native or own kind that is not well formed)
    try { core::validate_adjustments(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (smart-objects@1: a smart object's settings, its contents and contents inside contents)
    try { core::smart::validate_smart(doc); }
    catch (const core::Error& error) { issue("broken_value", "/smart_contents", {}, error.what()); }
    // (filters@1, PC4 節 D: a smart filter's file — a displacement map — an asset ref the book's folder holds)
    try {
        core::validate_filters(doc, [this](const std::string& ref, const std::string& suffix) {
            return dir_.empty() || skip_assets_ || store_.has(ref, suffix);
        });
    } catch (const core::Error& error) {
        issue("missing_asset", "/pages", {}, error.what());
    }
    // (vanishing-point@1, PC4 節 D6: a page's planes of 消点 — kept as read; not well formed, the book read-only)
    try { core::validate_vanishing(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (PC3: masks@1's settings and Quick Mask; vector@1, pen-shapes@1, transform@1, page-spec@1)
    try { core::validate_masks(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    try { core::vector::validate_vector(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (PC4: file-info@1, image-grid@1, psd-keep@1)
    try { core::validate_file_info(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    try { core::validate_psd_keep(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (PC4: brushes@1's dab brushes, their pictures and the brush state; patterns@1's patterns)
    try { core::validate_brushes(doc); }
    catch (const core::Error& error) { issue("broken_value", "/brush", {}, error.what()); }
    try { core::validate_patterns(doc); }
    catch (const core::Error& error) { issue("broken_value", "/patterns", {}, error.what()); }
    // (PC4 E6: layer-styles@1's styles, each in its normal form on a layer that takes one)
    try { core::validate_layer_styles(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (PC5 G-0: type@1's records, type layers and type styles, each in its normal form)
    try { core::type_text::validate_type(doc); }
    catch (const core::Error& error) { issue("broken_value", "/story", {}, error.what()); }
    // (groups@1, PC5 I-b: a group on a folder only, the blend pass_through a group's only)
    try { core::validate_groups(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (blend-channels@1, PC5 I-a: a flag for each colour channel of the page, on a page whose mode has them)
    try { core::validate_layer_basics(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (artboards@1, PC5 I-c: an artboard well formed, never a cover's or a spread's)
    try { core::validate_artboards(doc); }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    // (variables@1, PC5 I-d: the variables in their normal form; the pictures their values name in the book's folder)
    try {
        core::validate_variables(doc);
        if (doc.variables) doc.variables = core::variables_to_json(core::variables_from_json(*doc.variables));  // (its keys in their order)
        for (const auto& [ref, suffix] : core::variable_pictures(doc)) check_named(ref, suffix, "/variables", "picture of a data set");
    } catch (const core::Error& error) {
        issue("broken_value", "/variables", {}, error.what());
    }
    // (PC5 J-0: timeline@1's work area, video@1's video rows, in a page's anim of a book that names them — kept as read)
    try {
        const auto named = [&](std::string_view f) { return std::find(doc.features.begin(), doc.features.end(), f) != doc.features.end(); };
        core::validate_timeline(doc, named(core::kTimelineFeature), named(core::kVideoFeature));
        // (PC5 J-e2: the footage frames its video rows show, in the book's folder)
        for (const std::string& ref : core::footage_refs(doc)) check_named(ref, core::kFootageSuffix, "/pages", "footage frame of a video layer");
    }
    catch (const core::Error& error) { issue("broken_value", "/pages", {}, error.what()); }
    return doc;
}

// PC4: an asset the book names that only its folder holds (file-info@1's XMP and EXIF, psd-keep@1's blocks: read as they
// are written back), there or reported missing (the book opens read-only).
void Reader::check_named(const std::string& ref, std::string_view suffix, const std::string& at, std::string_view noun) {
    if (ref.empty() || dir_.empty() || !AssetStore::is_ref(ref)) return;
    if (!store_.has(ref, suffix)) issue("missing_asset", at, ref, "the " + std::string(noun) + " " + AssetStore::relpath(ref, suffix) + " is missing");
}

// psd-keep@1 (PC4): what a PSD's layer held that this build does not read. One not well formed is reported (the book opens
// read-only: it is never written without it).
void Reader::read_layer_files(core::Layer& layer, const Json& data, const std::string& at) {
    const Json* keep = find(data, "native_psd");
    if (keep == nullptr || keep->is_null()) return;
    const std::string here = at_key(at, "native_psd");
    try {
        layer.native_psd = core::psd_layer_keep_from_json(*keep);
    } catch (const core::Error& error) {
        issue("broken_value", here, {}, error.what());
        return;
    }
    for (const auto& [key, ref] : layer.native_psd->blocks) check_named(ref, core::kPsdBlockSuffix, here, "kept PSD block");
    check_named(layer.native_psd->ranges, core::kPsdBlockSuffix, here, "kept PSD blending ranges");
}

// file-info@1 and psd-keep@1 (PC4): the file a page was opened from and what its PSD held, kept under "native_source" and
// "native_psd" (taken out of the keys written back as they were read). What cannot be read is reported (the book opens
// read-only) and is kept as it was read: the page is never written without it.
void Reader::read_page_files(core::Page& page, const std::string& at) {
    if (const auto it = page.extra.find("native_source"); it != page.extra.end()) {
        try {
            if (!it->is_null()) page.native_source = core::native_source_from_json(*it);
            page.extra.erase(it);
        } catch (const core::Error& error) {
            issue("broken_value", at_key(at, "native_source"), {}, error.what());
        }
        if (page.native_source) {
            check_named(page.native_source->exif, core::kExifSuffix, at_key(at, "native_source"), "EXIF");
            check_named(page.native_source->xmp, core::kXmpSuffix, at_key(at, "native_source"), "XMP");
        }
    }
    if (const auto it = page.extra.find("native_psd"); it != page.extra.end()) {
        try {
            if (!it->is_null()) page.native_psd = core::psd_page_keep_from_json(*it);
            page.extra.erase(it);
        } catch (const core::Error& error) {
            issue("broken_value", at_key(at, "native_psd"), {}, error.what());
        }
        if (page.native_psd) {
            for (const core::PsdResource& r : page.native_psd->resources) check_named(r.ref, core::kPsdBlockSuffix, at_key(at, "native_psd"), "kept PSD resource");
            for (const core::PsdGlobal& g : page.native_psd->globals) check_named(g.ref, core::kPsdBlockSuffix, at_key(at, "native_psd"), "kept PSD block");
        }
    }
}

// PC5 J-0 (SPEC.md PROD-01): a page's layer comps, slices, notes and measuring, taken out of the keys written back as they
// were read (one that cannot be read — a key, a type or a value this build does not know — is reported and kept so: the
// book is read-only). An empty one is as none.
void Reader::read_page_production(core::Page& page, const std::string& at) {
    const auto take = [&](std::string_view key, const auto& read) {
        const auto it = page.extra.find(std::string(key));
        if (it == page.extra.end()) return;
        try {
            if (!it->is_null()) read(*it);
        } catch (const core::Error& error) {
            issue("broken_value", at_key(at, std::string(key)), {}, error.what());
            return;
        }
        page.extra.erase(it);
    };
    take(core::kLayerCompsKey, [&](const Json& raw) {
        core::LayerComps comps = core::layer_comps_from_json(raw);
        if (!comps.empty()) page.layer_comps = std::move(comps);
    });
    take(core::kSlicesKey, [&](const Json& raw) {
        core::Slices slices = core::slices_from_json(raw);
        if (!slices.empty()) page.slices = std::move(slices);
    });
    take(core::kAnnotationsKey, [&](const Json& raw) { page.annotations = core::annotations_from_json(raw); });
    take(core::kMeasureKey, [&](const Json& raw) {
        core::Measure measure = core::measure_from_json(raw);
        if (!measure.empty()) page.measure = std::move(measure);
    });
}

// PC5 I-c (artboards@1, SPEC.md AUTO-01「アートボード」): the page's artboard, taken out of the keys written back as they were
// read (one that cannot be read is reported and kept so: the book is read-only; a cover's or a spread's: validate_artboards).
void Reader::read_page_artboard(core::Page& page, const std::string& at) {
    const auto it = page.extra.find(std::string(core::kArtboardKey));
    if (it == page.extra.end()) return;
    try {
        if (!it->is_null()) page.artboard = core::artboard_from_json(*it);
    } catch (const core::Error& error) {
        issue("broken_value", at_key(at, std::string(core::kArtboardKey)), {}, error.what());
        return;
    }
    page.extra.erase(it);
}

// PC5 H-f (pixel-aspect@1, SPEC.md VIEW-01「ピクセル縦横比」): the page's pixel aspect ratio, taken out of the keys written back
// as they were read (one that cannot be read is reported and kept so: the book is read-only).
void Reader::read_page_pixel_aspect(core::Page& page, const std::string& at) {
    const auto it = page.extra.find(std::string(core::kPixelAspectKey));
    if (it == page.extra.end()) return;
    try {
        page.pixel_aspect = core::pixel_aspect_from_json(*it);
    } catch (const core::Error& error) {
        issue("broken_value", at_key(at, std::string(core::kPixelAspectKey)), {}, error.what());
        return;
    }
    page.extra.erase(it);
}

// file-info@1 (PC4): the book's File Info, kept under "file_info" (taken out of the keys written back as they were read; one
// that cannot be read is reported and kept so: the book is read-only).
void Reader::read_file_info(core::Document& doc) {
    const auto it = doc.extra.find("file_info");
    if (it == doc.extra.end()) return;
    try {
        if (!it->is_null()) doc.file_info = core::file_info_from_json(*it);
        doc.extra.erase(it);
    } catch (const core::Error& error) {
        issue("broken_value", "/file_info", {}, error.what());
        return;
    }
    if (doc.file_info) check_named(doc.file_info->xmp, core::kXmpSuffix, "/file_info", "XMP");
}

std::map<std::string, std::shared_ptr<const core::SmartContents>> Reader::read_smart_contents(const Json& payload, core::Binding binding) {
    std::map<std::string, std::shared_ptr<const core::SmartContents>> out;
    const Json* raw = find(payload, "smart_contents");
    if (raw == nullptr || raw->is_null()) return out;
    if (!raw->is_object()) {
        issue("broken_value", "/smart_contents", {}, "the smart object contents must be an object, not " + core::py_repr(*raw));
        return out;
    }
    for (const auto& [id, item] : raw->items()) {
        const std::string at = at_key("/smart_contents", id);
        auto contents = std::make_shared<core::SmartContents>();
        try {
            *contents = core::smart::contents_from_json(item);
        } catch (const core::Error& error) {
            issue("broken_value", at, {}, error.what());
            continue;
        }
        if (contents->kind == "page") {
            const Json* spec = find(item, "spec");
            const Json* page = find(item, "page");
            if (spec == nullptr || page == nullptr) {
                issue("broken_value", at, {}, "the contents of kind page hold their spec and page");
                continue;
            }
            contents->page = std::make_shared<core::Page>(read_contents_page(*page, at_key(at, "page"), read_spec(*spec), binding));
        } else if (AssetStore::is_ref(contents->asset) && AssetStore::is_suffix(contents->suffix)) {
            // (the file's bytes are read as it is drawn: here only that it is there)
            if (!dir_.empty() && !store_.has(contents->asset, contents->suffix)) {
                issue("missing_asset", at_key(at, "asset"), contents->asset,
                      "the smart object's file " + AssetStore::relpath(contents->asset, contents->suffix) + " is missing");
            }
            const Json* icc = find(contents->profile, "icc");
            if (icc != nullptr && icc->is_string() && AssetStore::is_ref(icc->get<std::string>()) && !dir_.empty() &&
                !store_.has(icc->get<std::string>(), core::kProfileSuffix)) {
                issue("missing_asset", at_key(at_key(at, "profile"), "icc"), icc->get<std::string>(),
                      "the ICC profile " + AssetStore::relpath(icc->get<std::string>(), core::kProfileSuffix) + " is missing");
            }
            // (PC3 A3: a PSD's linked-layer item, written back with the file)
            const Json* record = contents->psd && contents->psd->is_object() ? find(*contents->psd, "item") : nullptr;
            if (record != nullptr && record->is_string() && AssetStore::is_ref(record->get<std::string>()) && !dir_.empty() &&
                !store_.has(record->get<std::string>(), ".bin")) {
                issue("missing_asset", at_key(at_key(at, "psd"), "item"), record->get<std::string>(),
                      "the PSD's linked file record " + AssetStore::relpath(record->get<std::string>(), ".bin") + " is missing");
            }
        }
        out.emplace(id, std::move(contents));
    }
    return out;
}

// A smart object's page (its contents of kind page): read as a page of the book is, with its own spec — its channels, and
// PC3's paths, work path, clipping path and own paper (read_page_vectors: kept as the keys read, they would be written over
// what the page holds later) —; it has no lines, and (none given) no layers.
core::Page Reader::read_contents_page(const Json& raw, const std::string& at, const core::PageSpec& spec, core::Binding binding) {
    if (!raw.is_object()) format_error(at, "a page must be an object, not " + core::py_repr(raw));
    core::Page page;
    page.id = truthy_at(raw, "id") ? asis_str(raw, "id", {}, at) : core::new_page_id();
    page.art_ok = to_bool(raw, "art_ok", false);
    page.plan = asis_json(raw, "plan");
    page.index = find(raw, "index") != nullptr ? required_num(raw, "index", at) : Num(1);
    page.spec = spec;
    if (const Json* frames = find(raw, "frames")) {
        const Json items = iterable(*frames, at_key(at, "frames"));
        for (std::size_t i = 0; i < items.size(); ++i) page.frames.push_back(read_frame(items[i], at_index(at_key(at, "frames"), i)));
    }
    page.binding = binding;
    page.note = asis_str(raw, "note", "", at);
    page.name_ok = asis_bool(raw, "name_ok", false, at);
    page.stage = asis_str(raw, "stage", "name", at);
    page.spread_with = asis_opt_num(raw, "spread_with", at);
    page.numero = asis_bool(raw, "numero", true, at);
    page.effects = list_or_empty(raw, "effects");
    page.ruler = asis_json(raw, "ruler");
    page.rulers = list_or_empty(raw, "rulers");
    page.prims = list_or_empty(raw, "prims");
    page.onion_from = asis_opt_num(raw, "onion_from", at);
    page.lt_threshold = asis_opt_num(raw, "lt_threshold", at);
    const Json* fills_raw = find(raw, "fills");
    const Json fills = fills_raw ? *fills_raw : Json::object();
    if (!fills.is_object()) format_error(at_key(at, "fills"), "fills must be an object, not " + core::py_repr(fills));
    for (const auto& [role_name, rgb] : fills.items()) {
        const auto role = core::layer_role_from(role_name);
        if (!role) format_error(at_key(at, "fills"), core::py_repr_str(role_name) + " is not a valid LayerRole");
        page.fills.emplace_back(*role, numbers_of(rgb, at_key(at_key(at, "fills"), role_name)));
    }
    if (const Json* layers = find(raw, "layers")) {
        const Json items = iterable(*layers, at_key(at, "layers"));
        for (std::size_t i = 0; i < items.size(); ++i) page.layers.push_back(read_layer(items[i], at_index(at_key(at, "layers"), i)));
    }
    for (const auto& [key, value] : raw.items()) {
        if (!in(kPageKeys, key)) page.extra[key] = value;
    }
    {
        core::ColorModel model = read_color(page.extra, at);
        page.color = std::move(model.inks);
        page.rgb = std::move(model.rgb);
    }
    check_ink_rasters(page, raw, at);
    read_channels(page, at);
    read_page_vectors(page, at);
    read_page_files(page, at);  // (PC4: file-info@1, psd-keep@1)
    read_page_production(page, at);  // (PC5 J-0: layer-comps@1, slices@1, annotations@1, measure@1)
    return page;
}

std::string read_only_reason(const LoadReport& report) {
    std::vector<std::string> unknown_features;
    std::size_t problems = 0;
    const LoadIssue* first = nullptr;
    for (const auto& issue : report.issues) {
        if (issue.kind == "unknown_feature") {
            unknown_features.push_back(issue.message);
            continue;
        }
        ++problems;
        if (first == nullptr) first = &issue;
    }
    std::string reason;
    if (!unknown_features.empty()) {
        reason = "this book uses features this build does not support";
        for (std::size_t i = 0; i < unknown_features.size(); ++i) reason += (i == 0 ? ": " : "; ") + unknown_features[i];
    }
    if (problems > 0) {
        if (!reason.empty()) reason += ". ";
        reason += "this book needs repairs before it can be saved (" + std::to_string(problems) + " problem" +
                  (problems == 1 ? "" : "s") + "; first: " + first->kind + " at " +
                  (first->pointer.empty() ? "/" : first->pointer) + ": " + first->message + ")";
    }
    return reason;
}

}  // namespace

UnsupportedProjectVersion::UnsupportedProjectVersion(const std::string& message)
    : core::Error("unsupported_version", message) {}

Json LoadIssue::to_json() const {
    Json out = Json::object();
    out["kind"] = kind;
    out["pointer"] = pointer;
    if (!ref.empty()) out["ref"] = ref;
    out["message"] = message;
    return out;
}

Json LoadReport::to_json() const {
    Json out = Json::object();
    out["source_version"] = source_version;
    Json list = Json::array();
    for (const auto& issue : issues) list.push_back(issue.to_json());
    out["issues"] = std::move(list);
    return out;
}

void set_paper_check(PaperCheck check) { paper_check() = std::move(check); }
void set_profile_check(ProfileCheck check) { profile_check() = std::move(check); }

bool is_known_top_key(std::string_view key) { return in(kTopKeys, key); }
bool is_known_page_key(std::string_view key) { return in(kPageKeys, key); }
bool is_known_feature(std::string_view feature) {
    return feature == core::kColorRasterFeature || feature == core::kColorTilesFeature || feature == core::kExposureFeature ||
           feature == core::kColorStrokeFeature || feature == core::kPaperFeature || feature == core::kRubyLayoutFeature ||
           feature == core::kColorModeFeature || feature == core::kColorModelFeature || feature == core::kChannelsFeature ||
           feature == core::kAdjustmentsFeature || feature == core::kSmartObjectsFeature ||
           // PC3 (core/masks.hpp, core/vector.hpp)
           feature == core::kMasksFeature || feature == core::vector::kVectorFeature || feature == core::vector::kPenShapesFeature ||
           feature == core::vector::kTransformFeature || feature == core::vector::kPageSpecFeature ||
           // PC4 節 F (core/file_info.hpp, core/psd_keep.hpp, core/smart.hpp)
           feature == core::kFileInfoFeature || feature == core::kImageGridFeature || feature == core::kPsdKeepFeature ||
           feature == core::kFormatsFeature || feature == core::kCameraRawFeature ||
           // PC4 E-0 (core/brush_dabs.hpp, core/patterns.hpp)
           feature == core::kBrushesFeature || feature == core::kPatternsFeature ||
           // PC4 節 D (core/filter_kinds.hpp, core/vanishing.hpp)
           feature == core::kFiltersFeature || feature == core::kVanishingFeature ||
           // PC4 E6 (core/layer_styles.hpp)
           feature == core::kLayerStylesFeature ||
           // PC5 G-0 (core/type_text.hpp)
           feature == core::kTypeFeature ||
           // PC5 I-b (core/groups.hpp)
           feature == core::kGroupsFeature ||
           // PC5 J-0 (core/layer_comps.hpp, core/slices.hpp, core/annotations.hpp, core/measure.hpp, core/video.hpp)
           feature == core::kLayerCompsFeature || feature == core::kSlicesFeature || feature == core::kAnnotationsFeature ||
           feature == core::kMeasureFeature || feature == core::kTimelineFeature || feature == core::kVideoFeature ||
           // PC5 I-d (core/variables.hpp)
           feature == core::kVariablesFeature ||
           // PC5 I-a (core/layer_basics.hpp)
           feature == core::kLayerLocksFeature || feature == core::kBlendChannelsFeature ||
           // PC5 I-c (core/artboards.hpp)
           feature == core::kArtboardsFeature ||
           // PC5 J-f (core/smart.hpp)
           feature == core::smart::kPluginFiltersFeature ||
           // PC5 I-f (core/image_assets.hpp)
           feature == core::kImageAssetsFeature ||
           // PC5 H-f (core/pixel_aspect.hpp)
           feature == core::kPixelAspectFeature ||
           // komawari@1 (core/komawari.hpp)
           feature == core::kKomawariFeature ||
           // fukidashi@1 (core/fukidashi.hpp)
           feature == core::kFukidashiFeature ||
           // fukidashi@2 (core/fukidashi.hpp)
           feature == core::kFukidashi2Feature ||
           // fonts@1 (core/font_catalog.hpp)
           feature == core::fonts::kFontsFeature ||
           // figures@1, figures@2 (core/pose_library.hpp)
           feature == core::pose_library::kFiguresFeature || feature == core::pose_library::kFigures2Feature;
}

int project_version(const Json& payload) {
    std::int64_t version = 1;
    if (const Json* v = find(payload, "version")) {
        if (v->is_boolean()) {
            version = v->get<bool>() ? 1 : 0;
        } else if (v->is_number_integer() && !v->is_number_unsigned()) {
            version = v->get<std::int64_t>();
        } else {
            version = kReadableVersion + 1;  // not an int, or an int too big for this build
        }
        if (version > kReadableVersion) {
            throw UnsupportedProjectVersion("project.json version " + core::py_str(*v) +
                                            " is newer than this build supports (" + std::to_string(kReadableVersion) +
                                            "); update Genko");
        }
    }
    if (const Json* m = find(payload, "min_reader"); m && !m->is_null()) {
        const bool readable = m->is_boolean() || (m->is_number_integer() && !m->is_number_unsigned() &&
                                                  m->get<std::int64_t>() <= kReadableVersion);
        if (!readable) {
            throw UnsupportedProjectVersion("project.json needs Genko that reads version " + core::py_str(*m) +
                                            " (this build reads up to " + std::to_string(kReadableVersion) +
                                            "); update Genko");
        }
    }
    return static_cast<int>(std::clamp<std::int64_t>(version, -1000000, kReadableVersion));
}

namespace {

LoadResult load_parsed(const Json& payload, const core::ParseRepairs& repairs, const fs::path& dir,
                       const LoadOptions& options) {
    LoadResult result;
    Reader reader(dir, options, result.report, repairs);
    result.document = reader.migrate(payload);
    result.document.read_only_reason = read_only_reason(result.report);
    if (!dir.empty()) result.document.asset_dir = dir;  // (io.load_episode: episode.asset_dir = src)
    return result;
}

}  // namespace

LoadResult load_document_text(std::string_view text, const fs::path& dir, const LoadOptions& options) {
    core::ParseRepairs repairs;
    core::ParseOptions parse;
    parse.universal_newlines = true;  // (Python reads project.json with read_text)
    const Json payload = core::parse_python_json(text, &repairs, parse);
    return load_parsed(payload, repairs, dir, options);
}

LoadResult load_document_payload(const Json& payload, const fs::path& dir, const LoadOptions& options) {
    return load_parsed(payload, core::ParseRepairs{}, dir, options);
}

LoadResult load_document(const fs::path& dir, const LoadOptions& options) {
    return load_document_text(read_file(dir / "project.json"), dir, options);
}

}  // namespace genko::storage
