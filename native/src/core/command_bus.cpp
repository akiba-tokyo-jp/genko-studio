#include "core/command_bus.hpp"
#include "core/strict_ops.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/groups.hpp"
#include "core/layer_basics.hpp"
#include "core/artboards.hpp"
#include "core/variables.hpp"
#include "core/video.hpp"
#include "core/adjust.hpp"
#include "core/adjust_kinds.hpp"
#include "core/channels.hpp"
#include "core/covers.hpp"
#include "core/masks.hpp"
#include "core/ops_schema.hpp"
#include "core/ops_util.hpp"
#include "core/layer_styles.hpp"
#include "core/patterns.hpp"
#include "core/color_raster.hpp"
#include "core/pyconv.hpp"
#include "core/pyops.hpp"
#include "core/smart.hpp"
#include "core/studio.hpp"
#include "core/type_styles.hpp"
#include "core/type_text.hpp"

namespace genko::core {

namespace {

constexpr std::string_view kSeparator = " ‖ ";  // " ‖ " (Python's _usage)

bool is_op(const Json& op, std::string_view name) {
    const Json* value = get(op, "op");
    return value != nullptr && value->is_string() && value->get_ref<const std::string&>() == name;
}

// The op's entry in the public list (`genko schema`), when it has one.
const Json* schema_of(const Json& op) {
    const Json* name = get(op, "op");
    if (name == nullptr || !name->is_string()) return nullptr;
    for (const Json& entry : ops_schema()) {
        const Json* op_name = get(entry, "op");
        if (op_name != nullptr && *op_name == *name) return &entry;
    }
    return nullptr;
}

std::string join(const std::vector<std::string>& items, std::string_view separator) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += separator;
        out += items[i];
    }
    return out;
}

// define_brush's paper (BRUSH-01): this build's own key, never named an unknown key.
bool paper_key(const Json& op, std::string_view key) { return key == "paper" && is_op(op, "define_brush"); }
// add_stroke's color_rgb (PC4 E-0: the 描画色's precise values on a page of 16 or 32 bits): this build's own too.
bool stroke_colour_key(const Json& op, std::string_view key) { return key == "color_rgb" && is_op(op, "add_stroke"); }
// brushes@1 (PC4 E1): the keys of the line ops this build adds — add_stroke's line inputs, flow, blend and 背景色,
// define_brush's dab brush, set_brush's kind, 背景色 and reset, erase's brush (or block) with its opacity and flow.
bool dab_key(std::string_view op, std::string_view key) {
    if (op == "add_stroke") return key == "tilt" || key == "time_ms" || key == "wheel" || key == "flow" || key == "blend" || key == "background_rgb";
    if (op == "define_brush") return key == "engine" || key == "dabs" || key == "format";
    if (op == "set_brush") return key == "kind" || key == "background_rgb" || key == "reset";
    if (op == "erase" || op == "erase_raster") return key == "brush" || key == "block" || key == "opacity" || key == "flow";
    return false;
}

// PC4 E4 (SPEC.md COLOR-09「塗りつぶし・グラデーション」): gradient_fill's reverse, dither, blend, opacity and transparency,
// fill's blend and color_rgb.
bool fill_key(std::string_view op, std::string_view key) {
    if (op == "gradient_fill") return key == "reverse" || key == "dither" || key == "blend" || key == "opacity" || key == "transparency";
    if (op == "fill") return key == "blend" || key == "color_rgb";
    return false;
}

bool own_setting(const Json& op, std::string_view name, std::string_view key);
// patterns@1 (PC4 E3): a pattern fill — fill_area's and fill's pattern, add_layer's of kind fill.
bool pattern_key(std::string_view op, std::string_view key) { return key == "pattern" && (op == "fill_area" || op == "fill" || op == "add_layer"); }
// PC5 G-d (SPEC TEXT-02「検索と置換」): replace_text's whole_word — taken, so neither ignored nor unknown.
bool word_key(std::string_view op, std::string_view key) { return op == "replace_text" && key == "whole_word"; }
// PC5 J-e1 (timeline@1): set_animation's work — taken, but for an agent through MCP (core::public_animation_ops), which is
// given the public list's set_animation: an unknown key there, ignored, as Python says.
bool timeline_key(std::string_view op, std::string_view key) { return op == "set_animation" && key == "work" && !public_animation_ops(); }

// buchinuki@1 & declarative 3D panel placement: C++ native keys accepted without polluting Python's public ops_schema.
bool buchinuki_or_place_key(std::string_view op, std::string_view key) {
    if (key == "above_frames") {
        return op == "add_layer" || op == "set_layer" || op == "set_layers" || op == "adopt_candidate" ||
               op == "set_placement" || op == "place_asset";
    }
    if (key == "panel_place") return op == "add_figure" || op == "pose_figure";
    return false;
}

// Python's _usage: the keys given that the op does not take, and how the op is written. (`channel`: the op's "channel"
// is this build's own there — it names a channel or plate of its page: core::channel_target —, so not one of them; nor
// PC2's own settings, own_setting.)
std::string usage(const Json& op, bool channel = false) {
    const Json* schema = schema_of(op);
    if (schema == nullptr) return {};
    const std::string name = py_str(*get(op, "op"));
    std::vector<std::string> strange;
    for (const auto& [key, value] : op.items()) {
        if (!schema->contains(key) && key != "op" && key != "area" && !key.starts_with("_") && !paper_key(op, key) &&
            !stroke_colour_key(op, key) && !dab_key(name, key) && !pattern_key(name, key) && !fill_key(name, key) && !word_key(name, key) && !timeline_key(name, key) && !buchinuki_or_place_key(name, key) && !(key == "channel" && channel) &&
            !own_setting(op, name, key)) {
            strange.push_back(key);
        }
    }
    std::vector<std::string> keys;
    for (const auto& [key, value] : schema->items()) {
        if (key != "op" && key != "note") keys.push_back(key + ": " + py_str(value));
    }
    std::string out;
    if (!strange.empty()) out += std::string(kSeparator) + "unknown keys: " + join(strange, ", ");
    out += std::string(kSeparator) + py_str(*get(op, "op")) + " takes {" + join(keys, ", ") + "}";
    return out;
}

// Keys this build's ops take beyond Python's (the precise colour work: merge_visible's flatten, convert_layer's
// preserve_precision; BRUSH-01: define_brush's paper; TEXT-01's ruby by place: add_line's and edit_line's ruby_spans;
// channels@1: the pixel ops' channel; PC4 E-0: add_stroke's color_rgb — on a page that does not take it, the op says so
// in a note of its own). They are used, so not reported as ignored; the public list (`genko schema`) stays Python's.
bool native_key(std::string_view op, std::string_view key) {
    return (op == "merge_visible" && key == "flatten") || (op == "convert_layer" && key == "preserve_precision") ||
           (op == "define_brush" && key == "paper") || ((op == "add_line" || op == "edit_line") && key == "ruby_spans") ||
           ((op == "add_line" || op == "edit_line") && key == "native_type") ||  // (type@1, PC5 G-0)
           (op == "add_stroke" && key == "color_rgb") || dab_key(op, key) || fill_key(op, key) ||
           key == "contents" ||  // (smart-objects@1: any op on a smart object's page)
           // PC3 (masks@1): set_layer_mask's linked, density and feather_mm; a pixel op's layer_mask (its layer's mask
           // painted instead of its pixels)
           (op == "set_layer_mask" && (key == "linked" || key == "density" || key == "feather_mm")) ||
           (key == "layer_mask" && channel_target_op(op)) ||
           // PC3 B2: transform_area's mask (follow: the layer's mask moved with its pixels), paste's center_mm, fill_area's
           // preserve_transparency
           (op == "transform_area" && key == "mask") || (op == "paste" && key == "center_mm") ||
           (op == "fill_area" && key == "preserve_transparency") ||
           // PC3 C-c (SPEC COLOR-07): Filter › Liquify's strokes and its field's spacing
           (op == "liquify" && (key == "strokes" || key == "mesh_mm")) ||
           // PC4 E3 (patterns@1): a pattern fill — fill_area's and fill's pattern, add_layer's of kind fill
           pattern_key(op, key) ||
           word_key(op, key) ||  // (PC5 G-d)
           timeline_key(op, key) ||  // (PC5 J-e1)
           // PC5 I-a (layer-locks@1, blend-channels@1): set_layer's and set_layers' locks, set_layer's channels
           ((op == "set_layer" || op == "set_layers") && (key == "lock_all" || key == "lock_nest")) ||
           (op == "set_layer" && key == "blend_channels") || buchinuki_or_place_key(op, key);
}

// PC2 (SPEC COLOR-04): the settings of this build's own an op of Python's reads by what else it was given —
// filter_raster's kind of this build's own (its settings in the kinds' table, core/adjust_kinds: the local corrections'
// too) and a correction kind's native; put_raster's and import_psd's embedded_profile, with intent and bpc when it
// converts or assigns and profile or icc when it assigns (PC2d). Used, so not reported as ignored; a Python kind's own
// settings are reported as Python reports them (they are not in the public list either).
bool own_setting(const Json& op, std::string_view name, std::string_view key) {
    if (name == "filter_raster") {
        const Json* kind = get(op, "kind");
        if (kind == nullptr || !kind->is_string()) return false;
        const AdjustKind* found = adjust_kind(kind->get_ref<const std::string&>());
        if (found == nullptr || !found->filter) return false;
        if (key == "native") return true;
        if (found->group == "Python") return false;
        return std::any_of(found->params.begin(), found->params.end(), [key](const AdjustParam& p) { return p.key == key; });
    }
    if (name == "put_raster" || name == "import_psd") {
        if (key == "embedded_profile") return true;
        const Json* way = get(op, "embedded_profile");
        if (way == nullptr || !way->is_string()) return false;
        const std::string& said = way->get_ref<const std::string&>();
        if (key == "intent" || key == "bpc") return said == "convert" || said == "assign";
        if (key == "profile" || key == "icc") return said == "assign";
    }
    return false;
}

// Python's _unknown_keys: keys an op was given that it does not take (ignored, so said). `channels`: the ops whose
// "channel" was this build's own (it named a channel or plate of the op's page when the op ran: core::channel_target);
// another op's "channel" is ignored as Python ignores it, and said as Python says it.
std::vector<std::string> unknown_key_warnings(const Json& ops, const std::vector<char>& channels) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const Json& op = ops[i];
        if (!op.is_object()) continue;
        const Json* schema = schema_of(op);
        if (schema == nullptr) continue;
        std::vector<std::string> strange;
        const std::string name = py_str(*get(op, "op"));
        for (const auto& [key, value] : op.items()) {
            const bool known = schema->contains(key) || key == "op" || key == "area" || key == "page" || key == "id" ||
                               key == "note" || native_key(name, key) || own_setting(op, name, key) ||
                               (key == "channel" && i < channels.size() && channels[i]);
            if (!known && !key.starts_with("_")) strange.push_back(key);
        }
        if (!strange.empty()) {
            out.push_back("ops[" + std::to_string(i) + "] " + py_str(*get(op, "op")) +
                          ": unknown keys ignored: " + join(strange, ", "));
        }
    }
    return out;
}

std::size_t code_points(std::string_view text) {
    std::size_t n = 0;
    for (const char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    }
    return n;
}

const Page* first_page(const Document& doc, const Num& index) {
    for (const auto& page : doc.pages) {
        if (page->index == index) return page.get();
    }
    return nullptr;
}


// Python's _op_page_index: the page an op is about (its "page", or the page of the line a line op names).
std::optional<Num> op_page_index(const Document& doc, const Json& op) {
    // (type@1, PC5 節 G: the type ops that name a line by its "line" are about that line's page, whatever "page" says)
    static const std::set<std::string, std::less<>> kTypeLineOps{"edit_type", "type_info", "set_type", "type_style", "line_to_type_layer"};
    if (const Json* name = get(op, "op"); name != nullptr && name->is_string() && kTypeLineOps.contains(name->get_ref<const std::string&>())) {
        if (const Json* line_id = get(op, "line"); line_id != nullptr && !line_id->is_null()) {
            for (const StoryLine& line : doc.story) {
                if (line_id->is_string() && line.id == line_id->get_ref<const std::string&>()) return line.page_index;
            }
            return std::nullopt;
        }
    }
    if (const Json* page = get(op, "page")) {
        try {
            return Num(py_int(*page));
        } catch (const Error&) {
            return std::nullopt;
        }
    }
    static const std::set<std::string, std::less<>> kLineOps{"edit_line", "move_line", "delete_line",
                                                              "set_balloon_path", "cut_balloon"};
    const Json* name = get(op, "op");
    const Json* id = get(op, "id");
    if (name != nullptr && name->is_string() && kLineOps.contains(name->get_ref<const std::string&>()) &&
        id != nullptr && py_truthy(*id)) {
        for (const StoryLine& line : doc.story) {
            if (id->is_string() && line.id == id->get_ref<const std::string&>()) return line.page_index;
        }
    }
    return std::nullopt;
}

bool json_equals_string(const Json& value, std::string_view text) {
    return value.is_string() && value.get_ref<const std::string&>() == text;
}

// An op on a page someone else has locked: refused ("page N locked by <them>").
void check_held(const Document& doc, const Page& page, const Num& index, const Actor& actor) {
    const Json* owner = get(doc.page_locks, page.id);  // (v3: locks follow the page, not its position)
    // (PC5 J-g, the review's P3-3: an actor with an agent's rights — the control channel's — never goes through a lock, even
    // one under its own name: a person's lock is the person's, whoever names a token so)
    if (owner != nullptr && py_truthy(*owner) && (!json_equals_string(*owner, actor.name()) || actor.agent_rights())) {
        throw OpError("page " + index.repr() + " locked by " + py_str(*owner));
    }
}

bool one_of(std::string_view name, std::initializer_list<std::string_view> names) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

// strict_gates' families of ops (Python's LAYOUT_OPS and RASTER_EDIT_OPS, with the ops of later milestones: the
// rules go by name)
bool layout_op(std::string_view name) {
    return one_of(name, {"split_frame", "merge_frame", "resize_frame", "set_layout", "cut_frame", "move_gutter",
                         "add_frame", "delete_frame"});
}

bool raster_edit_op(std::string_view name) {
    return one_of(name, {"put_raster", "import_psd", "erase_raster", "erase", "filter_raster", "flood_fill", "fill",
                         "fill_area", "fill_enclosed", "trace_edit", "gradient_fill", "transform_area", "delete_area",
                         "paste", "set_stroke_width", "reshape_stroke", "trace_prims", "effect_to_layer", "add_shape",
                         "smudge", "vector_edit", "fill_gaps", "liquify", "render_prims"});
}

// (PC6, the review's P2-1: this build's own ops that change a layer's pixels — PC2's apply_image, hdr_toning, auto_adjust
// (a filter_raster of levels), fade_layer and trap, PC3's magic_erase, matting, outline_area, stroke_path,
// content_aware_scale and vanishing_point, PC4's painting tools, retouching and render_picture — under raster_edit_op's
// rule: on a printed layer only after the name is approved. They name their layer by "layer_id" or by "id" and take no
// role in "layer"; one that makes a new layer for what it draws (new_layer, content_aware_fill's output) is looked at
// after it too: a printed layer it drew or made is refused, CommandBus::apply. The ops that only move a layer —
// transform_layers, align_layers, distribute_layers, straighten_layer — are not drawing: SPEC AUTO-01's
// auto_align_layers)
constexpr std::string_view kDrawingOps[] = {"dodge", "burn", "sponge", "blur_brush", "sharpen_brush", "smudge_brush", "mixer_brush", "background_eraser",
                         "color_replacement", "clone_stamp", "healing_brush", "spot_healing", "history_brush", "content_aware_fill",
                         "apply_image", "hdr_toning", "auto_adjust", "fade_layer", "trap", "render_picture", "vanishing_point",
                         "content_aware_scale", "magic_erase", "matting", "outline_area", "stroke_path",
                         // (the review of pc6-A's P2-3: a pen layer's shape parts, as add_shape; a layer made again with its
                         // look kept — rasterized, its style made layers, its mask applied or made of its transparency,
                         // layers made one smart object — as convert_layer, bake_layer_styles and set_layer_mask; a smart
                         // object's picture changed — stacked, its contents replaced, relinked or brought up to date — as
                         // put_raster. Not here: what draws nothing on a layer's pixels — smart filters, layer styles,
                         // corrections, the vector mask, the scale marker, a page's colour mode or profile: SPEC AUTO-01)
                         "add_shape_part", "edit_shape_part", "combine_shape_parts", "move_shape_parts", "rasterize_layer",
                         "rasterize_lines", "layer_style_to_layers", "apply_layer_mask", "mask_from_transparency", "smart_convert",
                         "smart_stack", "smart_replace", "smart_relink", "smart_update"};

bool pixel_tool_op(std::string_view name) {
    return std::find(std::begin(kDrawingOps), std::end(kDrawingOps), name) != std::end(kDrawingOps);
}

// The key a drawing op reads the id of the layer it works on from (without it, the op takes the role in "layer"):
// put_raster and filter_raster read "id", flood_fill a role only, add_stroke and the other drawing ops "layer_id".
// strict_gates looks at that layer, found as the op finds it.
std::string_view layer_key(std::string_view name) {
    if (name == "put_raster" || name == "filter_raster") return "id";
    if (name == "flood_fill") return {};
    return "layer_id";
}

// bookops.NOT_PER_PAGE (and channels@1's ops that make or take pages: split_channels, merge_channels; this build's own)
bool not_per_page(std::string_view name) {
    return one_of(name, {"add_page", "delete_page", "duplicate_page", "import_pages", "reorder", "move_page",
                         "set_page_spec", "add_cover", "for_pages", "replace_text", "approve", "revoke",
                         "allow_chat_approval", "name_ok", "advance", "set_bible", "set_script", "define_brush",
                         "set_brush", "split_channels", "merge_channels",
                         // (variables@1, PC5 I-d: the book's variables and data sets)
                         "set_variables", "set_data_sets", "apply_data_set",
                         // (artboards@1, PC5 I-c: an artboard is a page made)
                         "add_artboard", "artboard_from_layers",
                         // (image-assets@1, PC5 I-f: 生成 → 画像アセット, the book's)
                         "set_image_assets"});
}

bool printed(const Layer& layer) { return layer.role != LayerRole::Name && layer.role != LayerRole::Draft; }

// The pages of the book whose name is (approved) or is not yet (!approved), as they are before an op (the pages stay
// shared: an op that changes one changes a copy).
std::vector<PagePtr> pages_named(const Document& doc, bool approved) {
    std::vector<PagePtr> out;
    for (std::size_t i = 0; i < doc.pages.size(); ++i) {
        if (!doc.pages[i] || doc.is_deferred(i)) continue;
        const bool state = approved ? doc.pages[i]->name_ok : page_named_or_autonomy(doc, *doc.pages[i]);
        if (state == approved) out.push_back(doc.pages[i]);
    }
    return out;
}

// The page of `id` in the book after an op (none: deleted, or not read).
const Page* page_now(const Document& doc, const PagePtr& was) {
    for (std::size_t i = 0; i < doc.pages.size(); ++i) {
        if (doc.pages[i] == was) return was.get();  // (not changed)
        if (doc.pages[i] && !doc.is_deferred(i) && doc.pages[i]->id == was->id) return doc.pages[i].get();
    }
    return nullptr;
}

// The panels where they are on the page: each panel's id, box and drawn shape, and the panels in it (its border, its
// look, the bow of its edges — set_frame's, open to anyone after the name as in Python — are not the layout).
bool same_layout(const std::vector<Frame>& a, const std::vector<Frame>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const Frame& x = a[i];
        const Frame& y = b[i];
        if (!(x.id == y.id && x.rect.x == y.rect.x && x.rect.y == y.rect.y && x.rect.width == y.rect.width && x.rect.height == y.rect.height))
            return false;
        if (x.poly.has_value() != y.poly.has_value() || x.over != y.over) return false;  // (komawari@1: which panel lies over is the layout)
        if (x.poly) {
            if (x.poly->size() != y.poly->size()) return false;
            for (std::size_t k = 0; k < x.poly->size(); ++k) {
                if (!((*x.poly)[k].x == (*y.poly)[k].x) || !((*x.poly)[k].y == (*y.poly)[k].y)) return false;
            }
        }
        if (!same_layout(x.children, y.children)) return false;
    }
    return true;
}

bool same_rect_mm(const Rect& a, const Rect& b) { return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height; }

// (PC6, the review's P1-1: strict_gates keeps an approved name's layout for a person to change — the layout ops by name
// before the op, check_strict; and after any other op of one who cannot approve, the pages whose name was approved with
// their panels and paper as they were: the page's size — rotate_pages, crop_page, set_canvas_size, trim_page, reveal_all,
// resize_pages, set_artboard's size — moves the panels with the page. set_page_spec, the book's paper, is Python's and
// left to anyone, as in Python)
void check_approved_layouts(const std::vector<PagePtr>& before, const Document& after) {
    for (const PagePtr& was : before) {
        const Page* now = page_now(after, was);
        if (now == nullptr || now == was.get()) continue;
        if (!same_layout(was->frames, now->frames) || !same_rect_mm(was->paper_rect_mm(), now->paper_rect_mm()) ||
            !same_rect_mm(was->trim_rect_mm(), now->trim_rect_mm())) {
            throw OpError("page " + now->index.repr() + ": the name is approved; a person must revoke it before the layout changes (strict_gates)");
        }
    }
}

// (PC6, the review's P2-1: pixel_tool_op's ops, after them — a printed layer of a page whose name is not approved yet
// that they drew on, or made, is refused as drawing on it before the op is, check_strict)
// `contents`: the book's smart object contents before the op — a printed smart object whose contents it replaced (smart_replace,
// smart_relink, smart_update: the layer the same, its picture not) is drawn on too.
void check_unnamed_drawing(const std::vector<PagePtr>& before, const std::map<std::string, std::shared_ptr<const SmartContents>>& contents,
                           const Document& after, const std::string& name) {
    const auto replaced = [&](const Layer& layer) {
        const std::optional<std::string> id = smart::contents_id(layer);
        if (!id) return false;
        const auto was = contents.find(*id);
        const auto now = after.smart_contents.find(*id);
        return was == contents.end() || now == after.smart_contents.end() || was->second != now->second;
    };
    for (const PagePtr& was : before) {
        const Page* now = page_now(after, was);
        if (now == nullptr || now == was.get()) continue;
        for (const Layer& layer : now->layers) {
            if (kept_off_print(layer)) continue;
            const auto old = std::find_if(was->layers.begin(), was->layers.end(), [&](const Layer& l) { return l.id == layer.id; });
            if (old == was->layers.end() || !same_locked_look(*old, layer) || replaced(layer)) {
                throw OpError(name + " on a printed layer needs name_ok on page " + now->index.repr() + " (strict_gates)");
            }
        }
        // (a printed layer it took away is drawing on the page too, as delete_layers: the review of pc6-A's P3-5)
        for (const Layer& layer : was->layers) {
            if (kept_off_print(layer)) continue;
            if (std::none_of(now->layers.begin(), now->layers.end(), [&](const Layer& l) { return l.id == layer.id; })) {
                throw OpError(name + " on a printed layer needs name_ok on page " + now->index.repr() + " (strict_gates)");
            }
        }
    }
}

// ops.PAGE_LOCAL_OPS, BOOK_OPS and LINE_OPS (the sets _touched_pages looks names up in)
bool page_local_op(std::string_view name) {
    return one_of(name, {"import_psd", "set_animation", "add_anim_folder", "add_cel", "set_exposure", "set_exposures",
                         "set_camera_key", "set_light_table", "split_frame", "cut_frame", "move_gutter", "merge_frame",
                         "resize_frame", "set_frame", "add_frame", "delete_frame", "add_line", "name_ok", "advance",
                         "add_stroke", "fill", "fill_area", "fill_enclosed", "transform_area", "delete_area", "paste",
                         "set_stroke_width", "reshape_stroke", "delete_stroke", "put_raster", "set_layer", "gradient_fill",
                         "duplicate_layer", "merge_down", "set_layer_mask", "paint_mask", "set_note", "select_frame",
                         "flood_fill", "add_tone", "set_tone", "delete_tone", "add_effect", "edit_effect", "delete_effect",
                         "effect_to_layer", "edit_stroke", "simplify_stroke", "set_ruler", "add_ruler", "edit_ruler",
                         "delete_ruler", "ruler_from_3d", "camera_from_ruler", "add_prim3d", "add_scene", "edit_prim",
                         "delete_prim", "trace_prims", "lt_convert", "erase_raster", "erase", "reorder_layers",
                         "stamp_material", "add_mannequin", "pose_mannequin", "set_onion", "step_onion", "set_lt",
                         "add_layer", "delete_layer", "filter_raster", "add_shape", "store_area", "forget_area", "smudge",
                         "vector_edit", "trace_edit", "fill_gaps", "merge_layers", "merge_visible", "group_layers",
                         "move_layers", "convert_layer", "set_layers", "liquify", "ruler_to_layer", "add_figure",
                         "pose_figure", "add_head", "add_hand", "import_model", "set_camera", "set_light", "render_prims"});
}

bool book_op(std::string_view name) {
    return one_of(name, {"set_brush", "define_brush", "set_autosave", "add_ticket", "set_ticket", "reorder_lines",
                         // (image-assets@1, PC5 I-f: no page touched)
                         "set_image_assets"});
}

bool line_op(std::string_view name) {
    return one_of(name, {"edit_line", "move_line", "delete_line", "set_balloon_path", "cut_balloon"});
}

// Python reads the ops once before it applies any (ops._touched_pages, to know which pages to copy): it looks each
// op's name up in sets of ops until it meets one that may change any page. A name it cannot hash stops it there with
// a TypeError, outside apply_ops' checks (Python's command line ends with a traceback).
void read_as_touched_pages_does(const Json& ops) {
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const Json& op = ops[i];
        if (!op.is_object()) return;
        const Json* name = get(op, "op");
        if (name != nullptr && (name->is_array() || name->is_object())) {
            throw ApplyError("ops[" + std::to_string(i) + "] " + py_str(*name) + ": TypeError: unhashable type: '" +
                                 py_type_name(*name) + "'",
                             "python_error");
        }
        const std::string text = name != nullptr && name->is_string() ? name->get<std::string>() : std::string();
        const bool named = name != nullptr && name->is_string();
        if (named && (book_op(text) || line_op(text))) continue;
        if (!named || !page_local_op(text)) return;
        if ((text == "name_ok" || text == "advance") && !op.contains("page")) return;
        try {
            py_int(op.at("page"));
        } catch (const std::exception&) {
            return;
        }
    }
}

}  // namespace

std::vector<std::string_view> strict_drawing_ops() { return {std::begin(kDrawingOps), std::end(kDrawingOps)}; }

void check_page_held(const Document& doc, std::size_t row, const Actor& actor) {
    if (row < doc.pages.size()) check_held(doc, *doc.pages[row], doc.pages[row]->index, actor);
}

ApplyError::ApplyError(const std::string& message, std::string code) : Error(std::move(code), message) {}

std::optional<std::string> facing_problem(const Document& doc, const Page& a, const Page& b) {
    if (!(py_abs(a.index - b.index) == Num(1))) {
        return "pages " + a.index.repr() + " and " + b.index.repr() + " are not next to each other";
    }
    const bool b_first = b.index < a.index;  // (sorted by index, a first on a tie)
    const Page& first = b_first ? b : a;
    const Page& second = b_first ? a : b;
    const std::string start = doc.binding == Binding::Right ? "right" : "left";
    const std::string start_side = doc.start_side.value_or("");
    if (first.side(start_side) != start || second.side(start_side) == start) {
        return "pages " + first.index.repr() + " and " + second.index.repr() + " are two sides of one leaf, not a spread";
    }
    return std::nullopt;
}

// --- OpRegistry --------------------------------------------------------------------------------------------------

void register_core_ops(OpRegistry& registry) {
    register_book_ops(registry);
    register_frame_ops(registry);
    register_page_ops(registry);
    register_stroke_ops(registry);
    register_layer_ops(registry);
    register_color_ops(registry);
    register_ruler_ops(registry);
    register_anim_ops(registry);
    register_vector_ops(registry);
    register_arrange_ops(registry);
    register_line_ops(registry);
    register_bookpage_ops(registry);
    register_studio_ops(registry);
}

const OpRegistry& OpRegistry::builtin() {
    static const OpRegistry registry = [] {
        OpRegistry r;
        register_core_ops(r);
        return r;
    }();
    return registry;
}

// (PC5 G-c review P3-11: an op's function given again — render::ops_registry wraps every op so — keeps it a question when it
// is one; add_query and its asks say which)
void OpRegistry::add(std::string name, OpFunction function) { ops_[std::move(name)] = std::move(function); }

void OpRegistry::add_query(std::string name, OpFunction function) {
    asks_.erase(name);
    queries_.insert(name);
    ops_[std::move(name)] = std::move(function);
}

bool OpRegistry::is_query(std::string_view name) const { return queries_.find(name) != queries_.end(); }

void OpRegistry::add_query(std::string name, OpFunction function, std::function<bool(const Json&)> asks) {
    queries_.erase(name);
    asks_[name] = std::move(asks);
    ops_[std::move(name)] = std::move(function);
}

bool OpRegistry::is_query(const Json& op) const {
    const Json* name = op.is_object() ? get(op, "op") : nullptr;
    if (name == nullptr || !name->is_string()) return false;
    if (is_query(std::string_view(name->get_ref<const std::string&>()))) return true;
    const auto it = asks_.find(name->get_ref<const std::string&>());
    return it != asks_.end() && it->second && it->second(op);
}

void OpRegistry::set_area_resolver(AreaResolver resolver) { area_resolver_ = std::move(resolver); }

const OpFunction* OpRegistry::find(std::string_view name) const {
    const auto it = ops_.find(name);
    return it == ops_.end() ? nullptr : &it->second;
}

std::vector<std::string> OpRegistry::names() const {
    std::vector<std::string> out;
    for (const auto& [name, function] : ops_) out.push_back(name);
    return out;
}

// --- checks --------------------------------------------------------------------------------------------------------

std::size_t require_page(const Document& doc, const Json& op) {
    std::int64_t index = 0;
    const Json* page = get(op, "page");
    if (page != nullptr) {
        // (Python's int has no bound: a page number past 64 bits is only a page the book does not have)
        if (const auto big = py_big_int_text(*page)) throw OpError("no page " + *big);
    }
    try {
        if (page == nullptr) throw OpError("page (int) is required");
        index = py_int(*page);
    } catch (const Error&) {
        throw OpError("page (int) is required");
    }
    for (std::size_t i = 0; i < doc.pages.size(); ++i) {
        if (doc.pages[i]->index == Num(index)) return i;
    }
    throw OpError("no page " + std::to_string(index));
}

bool paper_on_every_page(const Json& op) {
    const Json* page = get(op, "page");
    return page == nullptr || page->is_null() || *page == Json("") || py_equals(*page, Json(0));
}

// PC5 G-c (review P2-1): the pages a type_style that changes a style of the book reaches — set, delete, redefine: the pages
// of the texts that take it (lines, type layers, and the pages showing smart object contents with such a type layer; Basic
// Paragraph: the texts of type@1). Their locks are asked, as set_text_gamma asks every page's.
static std::vector<std::size_t> type_style_pages(const Document& doc, const Json& op) {
    const std::string action = op.value("action", Json()).is_string() ? op["action"].get<std::string>() : std::string();
    if (action != "set" && action != "delete" && action != "redefine") return {};
    const Json* kind_value = get(op, "kind");
    if (kind_value == nullptr || (*kind_value != Json("character") && *kind_value != Json("paragraph"))) return {};
    const type_styles::Kind kind = *kind_value == Json("character") ? type_styles::Kind::Character : type_styles::Kind::Paragraph;
    std::string id;
    if (const Json* given = get(op, "id"); given != nullptr && given->is_string()) {
        id = given->get<std::string>();
    } else if (action == "redefine") {  // (no id: the style the text named takes at its range's start)
        const StoryLine* record = nullptr;
        if (const Json* line = get(op, "line"); line != nullptr && line->is_string()) {
            for (const StoryLine& l : doc.story) {
                if (l.id == line->get_ref<const std::string&>()) record = &l;
            }
        } else if (const Json* layer_id = get(op, "layer_id"); layer_id != nullptr && layer_id->is_string()) {
            if (const auto index = op_page_index(doc, op)) {
                if (const Page* page = first_page(doc, *index)) {
                    for (const Layer& l : page->layers) {
                        if (l.id == layer_id->get_ref<const std::string&>() && l.type) record = l.type.get();
                    }
                }
            }
        }
        if (record == nullptr) return {};
        std::int64_t at = 0;
        if (const Json* range = get(op, "range"); range != nullptr && range->is_array() && !range->empty() && (*range)[0].is_number_integer())
            at = (*range)[0].get<std::int64_t>();
        if (kind == type_styles::Kind::Character) {
            const auto found = type_styles::character_style_at(*record, at);
            if (!found) return {};
            id = *found;
        } else {
            id = type_styles::paragraph_style_at(*record, at);
        }
    } else {
        return {};
    }
    const bool basic = kind == type_styles::Kind::Paragraph && id == type_styles::kBasic;
    const auto reached = [&](const StoryLine& record, bool layer) {
        if (!type_styles::takes(record, kind, id)) return false;
        if (!basic) return true;
        return layer || record.native_type.has_value() || (record.style.is_object() && record.style.contains("features"));
    };
    std::set<std::size_t> out;
    for (const StoryLine& line : doc.story) {
        if (!reached(line, false)) continue;
        for (std::size_t i = 0; i < doc.pages.size(); ++i) {
            if (doc.pages[i]->index == line.page_index) out.insert(i);
        }
    }
    for (std::size_t i = 0; i < doc.pages.size(); ++i) {
        for (const Layer& layer : doc.pages[i]->layers) {
            if (layer.type && reached(*layer.type, true)) out.insert(i);
        }
    }
    for (const auto& [contents, held] : doc.smart_contents) {
        if (!held || !held->page) continue;
        const bool used = std::any_of(held->page->layers.begin(), held->page->layers.end(), [&](const Layer& l) { return l.type && reached(*l.type, true); });
        if (!used) continue;
        for (const std::size_t at : smart::pages_using(doc, contents)) out.insert(at);
    }
    return {out.begin(), out.end()};
}

// The page duplicate_layers or duplicate_channel copies onto (its to_page as the op reads it: require_page), or none — none
// given, "new" (a new page), or one the book does not have.
static std::optional<std::size_t> page_copied_onto(const Document& doc, const Json& op) {
    const Json* to = get(op, "to_page");
    if (to == nullptr || to->is_null() || *to == Json("new")) return std::nullopt;
    try {
        return require_page(doc, Json{{"page", *to}});
    } catch (const OpError&) {
        return std::nullopt;
    }
}

void check_page_lock(Document& doc, const Json& op, const Actor& actor) {
    const Json* name_value = get(op, "op");
    const std::string name = name_value != nullptr && name_value->is_string() ? name_value->get<std::string>() : "";
    const bool named = name_value != nullptr && name_value->is_string();
    if (named && name == "name_ok" && !actor.can_approve()) {  // (GATE_OPS)
        throw OpError(name + " needs a person (actor " + actor.name() + " cannot approve)");
    }
    if (named && (name == "undo" || name == "set_meta" || name == "set_bible" || name == "set_autosave")) return;
    if (named && (name == "set_paper" || name == "set_color_mode" || name == "set_inks" || name == "assign_profile" || name == "convert_profile" ||
                  name == "set_text_gamma" || name == "to_indexed" || name == "set_color_table" || name == "to_bitmap" ||
                  name == "set_duotone") &&
        paper_on_every_page(op)) {
        // (every page it changes is asked, as an op on each one is: Python asks none of them)
        for (const auto& each : doc.pages) check_held(doc, *each, each->index, actor);
        return;
    }
    if (named && (name == "delete_layers" || name == "bake_layer_styles")) {  // (PC5 I-a: "page": "all" — every page asked)
        const Json* page = get(op, "page");
        if (page != nullptr && page->is_string() && page->get_ref<const std::string&>() == "all") {
            for (const auto& each : doc.pages) check_held(doc, *each, each->index, actor);
            return;
        }
    }
    if (named && (name == "duplicate_layers" || name == "duplicate_channel")) {
        // (PC5 I-a, channels@1: the page it copies onto is asked too — found as the op finds it (2, 2.0, "2"…: the review's
        // P2-4) —, then its own; a page the book does not have is the op's to refuse)
        if (const std::optional<std::size_t> to = page_copied_onto(doc, op)) check_held(doc, doc.page(*to), doc.page(*to).index, actor);
    }
    if (named && name == "merge_channels") {  // (channels@1: every page it takes is asked)
        const Json* pages = get(op, "pages");
        for (const Json& wanted : pages != nullptr && pages->is_array() ? *pages : Json::array()) {
            if (!wanted.is_number_integer()) continue;
            for (const auto& each : doc.pages) {
                if (each->index == Num(wanted.get<std::int64_t>())) check_held(doc, *each, each->index, actor);
            }
        }
        return;
    }
    if (named && one_of(name, {"smart_profile", "smart_replace", "smart_relink", "smart_update", "smart_embed", "smart_link", "smart_to_page"})) {
        // (smart-objects@1, PC3 A1: the contents change on every page showing them — each is asked, then the op's own)
        const auto index = op_page_index(doc, op);
        const Page* page = index ? first_page(doc, *index) : nullptr;
        const Json* id = get(op, "id");
        if (page != nullptr && id != nullptr && id->is_string()) {
            for (const Layer& layer : page->layers) {
                if (layer.id != id->get_ref<const std::string&>()) continue;
                if (const auto contents = smart::contents_id(layer)) {
                    for (const std::size_t at : smart::pages_using(doc, *contents)) check_held(doc, doc.page(at), doc.page(at).index, actor);
                }
                break;
            }
        }
    }
    if (named && name == "set_camera_raw") {
        // (PC4 F-e: its "contents" a RAW file's development, not a page to work in — every page showing them is asked)
        const Json* id = get(op, "contents");
        if (id != nullptr && id->is_string() && doc.smart_contents.contains(id->get<std::string>())) {
            for (const std::size_t at : smart::pages_using(doc, id->get<std::string>())) check_held(doc, doc.page(at), doc.page(at).index, actor);
        }
        return;
    }
    if (named && name == "type_style") {  // (PC5 G-c review P2-1: a style of the book changed — the pages of its texts asked)
        for (const std::size_t at : type_style_pages(doc, op)) check_held(doc, doc.page(at), doc.page(at).index, actor);
    }
    // (Python takes a lock on a page the book does not have, and lets it go, without a word: refused here)
    const bool lock_op = named && (name == "lock_page" || name == "unlock_page");
    if (const Json* page_value = get(op, "page"); lock_op && page_value != nullptr) {
        if (const auto big = py_big_int_text(*page_value)) throw OpError("no page " + *big);
    }
    const auto index = op_page_index(doc, op);
    if (!index) return;
    const Page* page = first_page(doc, *index);
    if (page == nullptr) {
        if (lock_op) throw OpError("no page " + index->repr());
        return;
    }
    const std::string key = page->id;  // (v3: locks follow the page, not its position)
    const Json* owner = get(doc.page_locks, key);
    const bool owned = owner != nullptr && py_truthy(*owner);
    if (named && name == "lock_page") {
        const Json* agent = get(op, "agent");
        const std::string wanted = agent != nullptr && py_truthy(*agent) ? py_str(*agent) : actor.name();
        if (actor.name() != kLegacyActor && wanted != actor.name()) {
            throw OpError("cannot lock page " + index->repr() + " as " + wanted + " (actor is " + actor.name() + ")");
        }
        const bool owner_is_ai = owner != nullptr && owner->is_string() &&
                                 owner->get_ref<const std::string&>().starts_with("ai:");
        if (owned && !json_equals_string(*owner, wanted) && !(actor.can_approve() && owner_is_ai)) {
            throw OpError("page " + index->repr() + " locked by " + py_str(*owner));
        }
        doc.page_locks[key] = wanted;
        return;
    }
    if (named && name == "unlock_page") {
        if (owned && !json_equals_string(*owner, actor.name()) && !actor.can_approve()) {
            throw OpError("page " + index->repr() + " locked by " + py_str(*owner) + "; " + actor.name() +
                          " cannot unlock it");
        }
        doc.page_locks.erase(key);
        return;
    }
    check_held(doc, *page, *index, actor);
}

void check_strict(const Document& doc, const Json& op_in, const Actor& actor) {
    const Json* name_value = get(op_in, "op");
    std::string name = name_value != nullptr && name_value->is_string() ? name_value->get<std::string>() : std::string();
    const bool named = name_value != nullptr && name_value->is_string();
    const auto page_of = [&doc](const Json& op) -> const Page& { return doc.page(require_page(doc, op)); };
    if (named && (layout_op(name) || (name == "set_frame" && (op_in.contains("poly") || op_in.contains("over")))) && !actor.can_approve()) {
        const Page& page = page_of(op_in);
        if (page.name_ok) {
            throw OpError("page " + page.index.repr() +
                          ": the name is approved; a person must revoke it before the layout changes (strict_gates)");
        }
    }
    // (PC5 I-a: deleting, copying, ungrouping or baking printed layers is drawing on the page — named ids, or every layer)
    // (PC5 I-g: auto_blend_layers masks the layers named and makes a printed merged layer, auto_align_layers draws them again
    // — as transform_layers, but on the cylinder or sphere a filter of their pixels: both on printed layers after the name)
    if (named && one_of(name, {"delete_layers", "duplicate_layers", "ungroup_layers", "bake_layer_styles", "auto_align_layers", "auto_blend_layers"})) {
        const Json* page_value = get(op_in, "page");
        const bool all_pages = page_value != nullptr && page_value->is_string() && page_value->get_ref<const std::string&>() == "all";
        std::vector<const Page*> pages;
        if (all_pages) {
            for (const auto& each : doc.pages) pages.push_back(each.get());
        } else {
            pages.push_back(&page_of(op_in));
        }
        const Json* ids = get(op_in, "ids");
        const Json* id = get(op_in, "id");
        const bool hidden = truthy_at(op_in, "hidden");
        const bool empty = truthy_at(op_in, "empty");
        // (the review's P3-6: the layers the op takes — those named, or those hidden, empty or with effects — not every one)
        const auto taken = [&](const std::vector<Layer>& layers, std::size_t i) {
            const Layer& l = layers[i];
            if (ids != nullptr && ids->is_array() &&
                std::any_of(ids->begin(), ids->end(), [&](const Json& v) { return json_equals_string(v, l.id) || json_equals_string(v, py_str(l.parent_id)); }))
                return true;
            if (id != nullptr && name != "bake_layer_styles") return json_equals_string(*id, l.id) || json_equals_string(l.parent_id, py_str(*id));
            if (name == "delete_layers") return (hidden && !l.visible) || (empty && empty_layer(layers, i));
            if (name == "bake_layer_styles" && (ids == nullptr || !ids->is_array()))
                return l.style && l.style->is_object() && l.style->contains("effects") && !(*l.style)["effects"].empty();
            return false;
        };
        const Page* onto = nullptr;  // (duplicate_layers' page copied onto: its name approved too — the review's P2-4)
        if (name == "duplicate_layers") {
            if (const std::optional<std::size_t> to = page_copied_onto(doc, op_in)) onto = &doc.page(*to);
        }
        for (const Page* page : pages) {
            bool touched = false;
            for (std::size_t i = 0; i < page->layers.size() && !touched; ++i) touched = printed(page->layers[i]) && taken(page->layers, i);
            if (!touched) continue;
            if (!page_named_or_autonomy(doc, *page)) throw OpError(name + " on a printed layer needs name_ok on page " + page->index.repr() + " (strict_gates)");
            if (onto != nullptr && !page_named_or_autonomy(doc, *onto)) throw OpError(name + " of a printed layer onto page " + onto->index.repr() + " needs name_ok there (strict_gates)");
        }
        return;
    }
    // (PC5 J-e2, the coordinator's decision on the review's P2-5: a video layer's ops that take printed layers away — its
    // altered cels, its folder — or make printed layers of the footage's pixels are drawing on the page, after the name:
    // the footage laid as a new video layer or as layers, a frame altered or rasterized; a frame deleted, duplicated or
    // restored, every frame restored, where the video layer is printed)
    if (named && one_of(name, {"add_video_layer", "footage_to_layers", "video_alter", "rasterize_video", "video_delete", "video_duplicate",
                               "video_restore", "video_restore_all"})) {
        const Page& page = page_of(op_in);
        bool drawn = name == "footage_to_layers" || name == "video_alter" || name == "rasterize_video";
        if (name == "add_video_layer") {
            const Json* footage = get(op_in, "footage");
            drawn = footage != nullptr && !footage->is_null();
        } else if (!drawn) {  // (the video layer printed: its folder not a name's or a draft's)
            const Json* folder = get(op_in, "folder");
            for (const Layer& layer : page.layers) {
                if (folder != nullptr && json_equals_string(*folder, layer.id)) drawn = printed(layer);
            }
        }
        if (drawn && !page_named_or_autonomy(doc, page)) throw OpError(name + " on a printed layer needs name_ok on page " + page.index.repr() + " (strict_gates)");
    }
    if (named && name == "advance" && json_equals_string(op_in.value("to", Json(nullptr)), "finish")) {
        const Page& page = page_of(op_in);
        if (!page.art_ok && !review_at_end(doc)) throw OpError("page " + page.index.repr() + ": finish needs the art approved (strict_gates)");
    }
    if (named && one_of(name, {"merge_layers", "merge_visible", "set_layers", "move_layers", "group_layers"})) {
        const Page& page = page_of(op_in);
        std::vector<Json> ids;  // set(op.get("ids") or []), or every layer's id
        const bool every = truthy_at(op_in, "all") || name == "merge_visible";
        if (!every) {
            const Json* given = get(op_in, "ids");
            if (given != nullptr && py_truthy(*given)) {
                for (const Json& id : iterate(*given)) {
                    require_hashable(id);
                    ids.push_back(id);
                }
            }
        }
        const auto chosen = [&](const Layer& layer) {
            if (every) return true;
            return std::any_of(ids.begin(), ids.end(), [&](const Json& id) { return json_equals_string(id, layer.id); });
        };
        const bool any_printed =
            std::any_of(page.layers.begin(), page.layers.end(), [&](const Layer& l) { return chosen(l) && printed(l); });
        if (any_printed && !page_named_or_autonomy(doc, page) && (name == "merge_layers" || name == "merge_visible")) {
            throw OpError(name + " on a printed layer needs name_ok on page " + page.index.repr() + " (strict_gates)");
        }
        return;
    }
    // (channels@1: a pixel op on an alpha or spot channel changes that channel, not its layer: an alpha channel is never
    // printed, a spot channel is)
    if (const auto target = channel_target(doc, op_in); named && target && target->kind == ChannelTarget::Kind::Channel) {
        const Page& page = page_of(op_in);
        if (page.channels.at(target->index).kind == ChannelKind::Spot && !page_named_or_autonomy(doc, page)) {
            throw OpError(name + " on a spot channel (printed) needs name_ok on page " + page.index.repr() + " (strict_gates)");
        }
        return;
    }
    Json op = op_in;
    if (named && one_of(name, {"set_layer_mask", "paint_mask", "merge_down", "delete_layer", "duplicate_layer", "convert_layer"}) &&
        truthy_at(op_in, "id")) {
        op["layer_id"] = op_in["id"];  // (these name the layer by id: the same rule as drawing on it)
        name = "fill";
    }
    // (Python reads "layer_id" here for every op, which put_raster, filter_raster and flood_fill do not: a filter by id
    // went through, and a layer_id they ignore stood in for the layer they change)
    const std::string_view id_key = named ? layer_key(name) : std::string_view();
    if (named && (name == "add_stroke" || raster_edit_op(name)) && !id_key.empty() && truthy_at(op, id_key)) {
        const Page& page = page_of(op);
        // Match the drawing resolver's py_str conversion, including numeric ids.
        const std::string layer_id = py_str(*get(op, id_key));
        const Layer* target = nullptr;
        for (const Layer& layer : page.layers) {
            if (layer_id == layer.id) {
                target = &layer;
                break;
            }
        }
        // (a layer that is not printed — the name, a draft, or one set exportable:false — may be drawn on before the
        // name is approved: trying a line out does not change the page)
        if (target != nullptr && !kept_off_print(*target) && !page_named_or_autonomy(doc, page)) {
            throw OpError(name + " on a printed layer needs name_ok on page " + page.index.repr() + " (strict_gates)");
        }
        return;
    }
    if (named && name == "set_layer" && op.contains("exportable") && op["exportable"] == Json(true)) {
        const Page& page = page_of(op);
        const Json key = truthy_at(op, "id") ? op["id"] : (op.contains("layer") ? op["layer"] : Json(nullptr));
        const Layer* target = nullptr;
        for (const Layer& layer : page.layers) {
            if (json_equals_string(key, layer.id) || json_equals_string(key, to_string(layer.role))) {
                target = &layer;
                break;
            }
        }
        const bool drawn = target != nullptr && (target->stroke_count() > 0 || !target->patches.empty() || (target->shapes && !target->shapes->items.empty()) ||
                                                 (target->raster_png && !target->raster_png->empty()) ||
                                                 // (PC6, the review of pc6-A's P2-2: a precise page's pixels, a CMYK or Lab page's)
                                                 (target->color_raster && !target->color_raster->empty()) ||
                                                 (target->ink_raster && !target->ink_raster->empty()));
        if (drawn && printed(*target) && !target->exportable && !page_named_or_autonomy(doc, page)) {
            throw OpError("set_layer exportable on a drawn layer needs name_ok on page " + page.index.repr() +
                          " (strict_gates)");
        }
    }
    if (named && raster_edit_op(name)) {
        const Json* layer_value = get(op, "layer");
        const std::string layer = layer_value != nullptr && py_truthy(*layer_value) ? py_str(*layer_value)
                                  : name != "filter_raster"                        ? std::string("ink")
                                                                                   : std::string();
        if (layer != "name" && layer != "draft" && !layer.empty()) {
            const Page& page = page_of(op);
            if (!page_named_or_autonomy(doc, page)) {
                throw OpError(name + " on " + layer + " needs name_ok on page " + page.index.repr() + " (strict_gates)");
            }
        }
    }
    if (named && name == "add_line" && truthy_at(op, "frame_id") && !(op.contains("x_mm") && op.contains("y_mm"))) {
        throw OpError("add_line with frame_id needs explicit x_mm/y_mm (strict_gates)");
    }
}

void check_pages_kept(const Json& ops) {
    if (!ops.is_array()) return;
    for (const Json& item : ops) {
        if (!item.is_object()) continue;
        const Json* name = get(item, "op");
        const std::string n = name != nullptr && name->is_string() ? name->get<std::string>() : std::string();
        if (one_of(n, {"add_page", "delete_page", "duplicate_page", "import_pages", "reorder", "move_page", "add_cover", "split_channels",
                       "merge_channels", "add_artboard", "artboard_from_layers"})) {
            throw OpError(n + " cannot be repeated page by page");
        }
        // (channels@1: a channel copied into a new page makes a page)
        const Json* to = get(item, "to_page");
        if (n == "duplicate_channel" && to != nullptr && *to == Json("new")) throw OpError("duplicate_channel to a new page cannot be repeated page by page");
        // (PC6 review B P2-2: 演算 into a new page puts it after the page and numbers the rest again — the next repeat's
        // page number would be the page just made)
        const Json* result = get(item, "result");
        if (n == "calculations" && result != nullptr && *result == Json("page")) {
            throw OpError("calculations into a new page (result \"page\") cannot be repeated page by page");
        }
    }
}

Json expand_for_pages(const Document& doc, const Json& op) {
    const Json* ops = get(op, "ops");
    if (ops == nullptr || !ops->is_array() || ops->empty()) throw OpError("ops is the list of ops to run on each page");
    std::vector<std::string> names;
    for (const Json& item : *ops) {
        if (!item.is_object()) continue;
        const Json* name = get(item, "op");
        names.push_back(name != nullptr ? py_str(*name) : std::string("None"));
    }
    if (names.size() != ops->size()) throw OpError("ops is the list of ops to run on each page");
    for (const std::string& name : names) {
        if (not_per_page(name)) throw OpError(name + " cannot be repeated page by page");
    }
    check_pages_kept(*ops);
    const Json* pages_value = get(op, "pages");
    const Json wanted = pages_value != nullptr && py_truthy(*pages_value) ? *pages_value : Json("body");
    std::vector<Json> indexes;
    if (wanted == Json("all") || wanted == Json("body")) {
        for (const auto& page : doc.pages) {
            if (wanted == Json("all") || !is_cover(*page)) indexes.push_back(page->index.json());
        }
    } else {
        for (const Json& v : iterate(wanted)) {
            // (a page number past 64 bits stays its text: no page has it)
            const auto big = py_big_int_text(v);
            indexes.push_back(big ? Json(*big) : Json(to_int(v)));
        }
        for (const Json& index : indexes) {
            if (index.is_string() || first_page(doc, Num(index.get<std::int64_t>())) == nullptr) {
                throw OpError("no page " + py_str(index));
            }
        }
        // (Python also takes what it can turn into ints one by one: the text "12" is pages 1 and 2, a dict its keys,
        // 2.7 page 2; refused here)
        const bool page_numbers = wanted.is_array() && std::all_of(wanted.begin(), wanted.end(), [](const Json& v) {
            return v.is_number_integer();
        });
        if (!page_numbers) throw OpError("pages must be all, body or a list of page numbers");
    }
    Json out = Json::array();
    for (const Json& index : indexes) {
        for (const Json& item : *ops) {
            Json one = item;
            one["page"] = index;
            out.push_back(std::move(one));
        }
    }
    return out;
}

namespace {

// (PC3: the kinds and modifiers of an area the drawing build adds, render/area_kinds.cpp)
std::mutex g_area_keys_mutex;
std::set<std::string, std::less<>>& area_keys() {
    static std::set<std::string, std::less<>> keys;
    return keys;
}

}  // namespace

void add_area_key(std::string key) {
    const std::lock_guard lock(g_area_keys_mutex);
    area_keys().insert(std::move(key));
}

bool area_needs_resolving(const Json& area) {
    if (!area.is_object()) return false;
    // (channels@1: "channel", a page's alpha or spot channel — this build's own kind)
    for (const char* key : {"rect", "ellipse", "layer", "color", "all", "saved", "union", "intersect", "subtract", "invert",
                            "grow_mm", "feather_mm", "channel"}) {
        if (area.contains(key)) return true;
    }
    const std::lock_guard lock(g_area_keys_mutex);
    for (const auto& [key, value] : area.items()) {
        if (area_keys().contains(key)) return true;
    }
    return false;
}

std::optional<Json> resolve_plain_area(const Json& area) {
    if (!area.is_object() || area.size() != 1) return std::nullopt;
    const bool rect = area.contains("rect");
    if (!rect && !area.contains("ellipse")) return std::nullopt;
    // x, y, w, h = (float(v) for v in box)
    const std::vector<double> box = unpack_floats(area.begin().value(), 4);
    const double x = box[0], y = box[1], w = box[2], h = box[3];
    Json poly = Json::array();
    if (rect) {  // selops.rect_poly
        poly = Json::array({Json::array({x, y}), Json::array({x + w, y}), Json::array({x + w, y + h}), Json::array({x, y + h})});
    } else {  // selops.ellipse_poly(box, n=72)
        constexpr double kTau = 6.283185307179586;  // math.tau
        const double cx = x + w / 2, cy = y + h / 2, rx = w / 2, ry = h / 2;
        for (int k = 0; k < 72; ++k) {
            const double angle = kTau * k / 72;
            poly.push_back(Json::array({py_round(cx + rx * py_cos(angle), 3), py_round(cy + ry * py_sin(angle), 3)}));
        }
    }
    return Json::object({{"poly", std::move(poly)}});
}

std::vector<std::string> validate_document(const Document& doc) {
    std::vector<std::string> warnings;
    std::set<std::string> ids;
    for (const auto& page : doc.pages) ids.insert(page->id);
    for (const StoryLine& line : doc.story) {
        const Page* page = first_page(doc, line.page_index);
        if (page == nullptr) {
            warnings.push_back("line " + line.id + ": page " + line.page_index.repr() + " does not exist");
            continue;
        }
        if (line.frame_id && !line.frame_id->empty() && page->find_frame(*line.frame_id) == nullptr) {
            warnings.push_back("line " + line.id + ": frame " + *line.frame_id + " is not on page " +
                               line.page_index.repr());
        }
    }
    for (const auto& page : doc.pages) {
        std::set<std::string> leaves;
        for (const Frame* frame : page->leaf_frames()) leaves.insert(frame->id);
        for (const Layer& layer : page->layers) {
            if (layer.kind == LayerKind::Placed && layer.frame_id && !layer.frame_id->empty() &&
                !leaves.contains(*layer.frame_id)) {
                warnings.push_back("page " + page->index.repr() + " layer " + layer.id + ": panel " + *layer.frame_id +
                                   " is gone (placed art will not clip)");
            }
            // (smart-objects@1: a picture's smart object follows its panel as placed art does)
            if (layer.kind == LayerKind::Smart && layer.frame_id && !layer.frame_id->empty() && !leaves.contains(*layer.frame_id)) {
                warnings.push_back("page " + page->index.repr() + " layer " + layer.id + ": panel " + *layer.frame_id +
                                   " is gone (the smart object will not clip)");
            }
        }
    }
    if (doc.page_locks.is_object()) {
        for (const auto& [key, owner] : doc.page_locks.items()) {
            if (!ids.contains(key)) warnings.push_back("page lock on unknown page " + key);
        }
    }
    for (const auto& page : doc.pages) {
        if (!page->spread_with || !(page->index < *page->spread_with)) continue;
        const Page* partner = first_page(doc, *page->spread_with);
        const std::optional<std::string> problem =
            partner != nullptr ? facing_problem(doc, *page, *partner)
                               : std::optional<std::string>("spread partner " + page->spread_with->repr() + " missing");
        if (problem) {
            warnings.push_back("spread " + page->index.repr() + "-" + page->spread_with->repr() + ": " + *problem);
        }
    }
    return warnings;
}

Json journal_op(const Json& op) {
    Json out = op;
    if (out.is_object()) {
        const auto it = out.find("png_base64");
        if (it != out.end() && it->is_string()) {
            *it = "<" + std::to_string(code_points(it->get_ref<const std::string&>())) + " base64 chars>";
        }
        // (BRUSH-01: define_brush's paper picture, kept by the book as an asset)
        if (is_op(out, "define_brush")) {
            if (const auto paper = out.find("paper"); paper != out.end() && paper->is_object()) {
                if (const auto png = paper->find("png"); png != paper->end() && png->is_string()) {
                    *png = "<" + std::to_string(code_points(png->get_ref<const std::string&>())) + " base64 chars>";
                }
            }
            // (brushes@1, PC4 E1 — review P3-1: a dab brush's pictures — tips and textures as "png", upstream's tiles'
            // "data" under "sampled" and "tile" — kept by the book as assets)
            const std::function<void(Json&)> pictures = [&pictures](Json& v) {
                if (!v.is_object()) return;
                for (auto& [key, child] : v.items()) {
                    if (key == "png" && child.is_string()) {
                        child = "<" + std::to_string(code_points(child.get_ref<const std::string&>())) + " base64 chars>";
                    } else if ((key == "sampled" || key == "tile") && child.is_object() && child.contains("data")) {
                        Json& data = child["data"];
                        if (data.is_string()) data = "<" + std::to_string(code_points(data.get_ref<const std::string&>())) + " base64 chars>";
                        if (data.is_array()) data = "<" + std::to_string(data.size()) + " values>";
                    } else {
                        pictures(child);
                    }
                }
            };
            if (const auto dabs = out.find("dabs"); dabs != out.end()) pictures(*dabs);
        }
        // (patterns@1, PC4 E3: a pattern's picture — add_pattern's, and a fill's pattern given whole — kept by the book as
        // an asset)
        const auto pattern_picture = [](Json& holder) {
            for (const char* key : {"png", "gkcr", "gkir"}) {
                if (const auto data = holder.find(key); data != holder.end() && data->is_string()) {
                    *data = "<" + std::to_string(code_points(data->get_ref<const std::string&>())) + " base64 chars>";
                }
            }
        };
        if (is_op(out, "add_pattern")) pattern_picture(out);
        if (const auto pattern = out.find("pattern"); pattern != out.end() && pattern->is_object()) pattern_picture(*pattern);
        // (layer-styles@1, PC4 E6: a style's patterns given whole — set_layer_style's and add_layer_effect's)
        const auto style_pictures = [&pattern_picture](Json& effects) {
            if (!effects.is_array()) return;
            for (Json& e : effects) {
                if (!e.is_object()) continue;
                if (const auto p = e.find("pattern"); p != e.end() && p->is_object()) pattern_picture(*p);
                if (const auto t = e.find("texture"); t != e.end() && t->is_object()) {
                    if (const auto p = t->find("pattern"); p != t->end() && p->is_object()) pattern_picture(*p);
                }
            }
        };
        if (is_op(out, "set_layer_style")) {
            if (const auto style = out.find("style"); style != out.end() && style->is_object() && style->contains("effects")) style_pictures((*style)["effects"]);
        } else if (is_op(out, "add_layer_effect")) {
            if (const auto effect = out.find("effect"); effect != out.end() && effect->is_object()) {
                Json one = Json::array({*effect});
                style_pictures(one);
                *effect = one[0];
            }
        }
        // (PC2a: a 3D LUT file's text a color_lookup gives — add_layer's and set_layer's adjust, set_adjustment's and
        // filter_raster's own —: its table is the book's asset, and an op is not done again from the journal)
        const auto file_text = [](Json& holder) {
            if (const auto data = holder.find("data"); data != holder.end() && data->is_string()) {
                *data = "<" + std::to_string(code_points(data->get_ref<const std::string&>())) + " chars>";
            }
        };
        if (is_op(out, "add_layer") || is_op(out, "set_layer")) {
            if (const auto adjust = out.find("adjust"); adjust != out.end() && adjust->is_object() && adjust->value("kind", Json()) == Json("color_lookup")) {
                file_text(*adjust);
            }
        } else if (is_op(out, "set_adjustment") || (is_op(out, "filter_raster") && out.value("kind", Json()) == Json("color_lookup"))) {
            file_text(out);
        }
        // (variables@1, PC5 I-d: a data set's picture given as its bytes — kept by the book as an asset)
        if (is_op(out, "set_data_sets")) {
            if (const auto sets = out.find("data_sets"); sets != out.end() && sets->is_array()) {
                for (Json& set : *sets) {
                    if (!set.is_object() || !set.contains("values") || !set["values"].is_array()) continue;
                    for (Json& value : set["values"]) {
                        if (!value.is_object() || !value.contains("value") || !value["value"].is_object()) continue;
                        Json& picture = value["value"];
                        if (const auto data = picture.find("data"); data != picture.end() && data->is_string()) {
                            *data = "<" + std::to_string(code_points(data->get_ref<const std::string&>())) + " base64 chars>";
                        }
                    }
                }
            }
        }
    }
    return out;
}

// --- page numbers ------------------------------------------------------------------------------------------------

void PageMapping::set(const Num& from, std::optional<std::int64_t> to) {
    for (auto& [key, value] : items_) {
        if (key == from) {  // (a dict: the key keeps its place and takes the new value)
            value = to;
            return;
        }
    }
    items_.emplace_back(from, to);
}

std::optional<std::int64_t> PageMapping::get(const Num& from) const {
    for (const auto& [key, value] : items_) {
        if (key == from) return value;
    }
    return std::nullopt;
}

std::optional<std::int64_t> PageMapping::get(const Json& from) const {
    require_hashable(from);  // (a dict lookup: a list or a dict is a TypeError)
    if (from.is_boolean()) return get(Num(from.get<bool>() ? 1 : 0));  // (Python: True == 1)
    if (const auto number = Num::from_json(from)) return get(*number);
    return std::nullopt;
}

void remap_page_refs(Document& doc, const PageMapping& mapping) {
    for (StoryLine& line : doc.story) {
        if (const auto to = mapping.get(line.page_index); to && *to != 0) line.page_index = Num(*to);
    }
    for (std::size_t i = 0; i < doc.pages.size(); ++i) {
        const auto to = mapping.get(doc.pages[i]->index);
        if (to && *to != 0 && !doc.pages[i]->index.same(Num(*to))) doc.edit_page(i).index = Num(*to);
    }
    const auto remapped = [&](const std::optional<Num>& value) -> std::optional<Num> {
        if (!value) return std::nullopt;
        const auto to = mapping.get(*value);
        return to ? std::optional<Num>(Num(*to)) : std::nullopt;
    };
    const auto same = [](const std::optional<Num>& a, const std::optional<Num>& b) {
        return a.has_value() == b.has_value() && (!a || a->same(*b));
    };
    for (std::size_t i = 0; i < doc.pages.size(); ++i) {
        const Page& page = *doc.pages[i];
        const auto spread = remapped(page.spread_with);
        const auto onion = remapped(page.onion_from);
        if (!same(spread, page.spread_with)) doc.edit_page(i).spread_with = spread;
        if (!same(onion, doc.pages[i]->onion_from)) doc.edit_page(i).onion_from = onion;
    }
    if (doc.tickets.is_array()) {
        for (Json& ticket : doc.tickets) {
            if (!ticket.is_object()) {
                throw PyUncaught("AttributeError", "'" + py_type_name(ticket) + "' object has no attribute 'get'");
            }
            const auto at = ticket.find("page_index");
            if (at == ticket.end() || at->is_null()) continue;
            if (const auto to = mapping.get(*at)) {
                *at = *to;
            } else {
                ticket["status"] = "orphaned";
            }
        }
    }
}

void reorder_pages(Document& doc, const std::vector<Num>& order) {
    std::vector<PagePtr> pages;
    pages.reserve(order.size());
    for (const Num& index : order) {
        PagePtr found;
        for (const auto& page : doc.pages) {
            if (page->index == index) found = page;  // (by_index: the last page with the number)
        }
        if (!found) throw OpKeyError(index.repr());
        pages.push_back(found);
    }
    doc.pages = std::move(pages);
    PageMapping mapping;
    for (std::size_t n = 0; n < order.size(); ++n) mapping.set(order[n], static_cast<std::int64_t>(n + 1));
    remap_page_refs(doc, mapping);
}

// --- CommandBus ----------------------------------------------------------------------------------------------------

CommandBus::CommandBus(const OpRegistry& registry) : registry_(registry) {}

namespace {

// A book whose pages are not all read yet (Document::deferred: the first page is shown while the others are read)
// takes the ops that keep to a page that is read, the book's own settings and its lines; any other op could reach a
// page whose strokes and pictures are missing here, and waits until they are read.
void refuse_unread_pages(const Document& doc, const Json& ops) {
    if (doc.deferred.empty()) return;
    for (const Json& op : ops) {
        const Json* name = op.is_object() ? get(op, "op") : nullptr;
        const std::string text = name != nullptr && name->is_string() ? name->get<std::string>() : std::string();
        if (book_op(text) || line_op(text)) continue;
        bool read = false;
        if (page_local_op(text)) {
            try {
                read = !doc.is_deferred(require_page(doc, op));
            } catch (const std::exception&) {
            }
        }
        if (!read) throw ApplyError("the book's pages are still being read: try again in a moment", "page_not_loaded");
    }
}

// (each picture once, however many layers share it: as validate_color_document counts the budget)
std::size_t color_raster_bytes(const Document& doc) {
    std::unordered_set<const std::string*> seen;
    std::size_t bytes = 0;
    for (const PagePtr& page : doc.pages) {
        for (const Layer& layer : page->layers) {
            if (layer.color_raster && seen.insert(layer.color_raster.get()).second) bytes += layer.color_raster->size();
        }
    }
    return bytes;
}

// ... and an op that did change such a page anyway is refused with the whole batch; so is one that makes the
// precise colour pictures bigger, since the book's budget for them (validate_color_document) cannot count the pages
// not read yet.
void refuse_changed_unread_pages(const Document& before, const Document& after) {
    if (before.deferred.empty()) return;
    for (const PagePtr& page : before.deferred) {
        if (std::find(after.pages.begin(), after.pages.end(), page) == after.pages.end()) {
            throw ApplyError("the book's pages are still being read: try again in a moment", "page_not_loaded");
        }
    }
    if (color_raster_bytes(after) > color_raster_bytes(before)) {
        throw ApplyError("the book's pages are still being read: try again in a moment", "page_not_loaded");
    }
}

// smart-objects@1 (PC3 A0): an op given "contents" ("sc_…") works on that smart object's page — the only page (1) of a book
// of its own, without lines, locks or gates, the book's settings, studio and assets as they are — and the page it leaves
// goes back into the contents (every smart object showing them, on any page, shows the change). What it may change
// besides that page are the book's tables, files and contents (a smart object made inside); an op that changes the lines,
// the pages, their panels, approvals or the book's own settings is refused. Asked first: the lock of every page showing
// the contents (they would look different). What the op reports, its report; its warnings, said of the contents.
std::optional<Json> apply_in_contents(const CommandBus& bus, Document& work, const Json& op, const Actor& actor, bool dry_run, Json& warnings,
                                      const std::string& prefix, const std::string& name) {
    const Json& target = op["contents"];
    const std::string id = target.is_string() ? target.get<std::string>() : std::string();
    const auto found = work.smart_contents.find(id);
    if (found == work.smart_contents.end() || !found->second) throw ApplyError(prefix + "no smart object contents " + py_str(target));
    if (found->second->kind != "page" || !found->second->page) {
        throw ApplyError(prefix + "the smart object contents " + id + " are a file, not a page");
    }
    const bool refused = not_per_page(name) || layout_op(name) || line_op(name) || book_op(name) ||
                         one_of(name, {"set_frame", "select_frame", "add_line", "lock_page", "unlock_page", "name_ok", "advance", "approve",
                                       "revoke", "for_pages", "undo", "set_meta", "set_spread", "set_assignee"});
    if (refused) throw ApplyError(prefix + "this op cannot be used inside smart object contents");
    for (const std::size_t at : smart::pages_using(work, id)) {
        try {
            check_held(work, work.page(at), work.page(at).index, actor);
        } catch (const OpError& error) {
            throw ApplyError(prefix + error.what());
        }
    }
    const PagePtr page = found->second->page;
    Document inner = work;
    inner.pages = {page};
    inner.deferred.clear();
    inner.story.clear();
    inner.page_locks = Json::object();
    inner.strict_gates = false;
    Json one = op;
    one.erase("contents");
    ApplyResult result;
    try {
        result = bus.apply(inner, Json::array({one}), actor, dry_run);
    } catch (const ApplyError& error) {
        std::string message = error.what();
        const std::string head = "ops[0] " + name + ": ";
        if (message.starts_with(head)) message = message.substr(head.size());
        throw ApplyError(prefix + message, error.code());
    }
    const Document& after = result.doc;
    const bool same_book = after.pages.size() == 1 && after.pages[0]->id == page->id && after.pages[0]->index == page->index &&
                           after.story.empty() && after.page_locks == Json::object() && after.title == work.title &&
                           after.episode == work.episode && after.binding == work.binding && after.tickets == work.tickets &&
                           after.nombre == work.nombre && after.bible.plot == work.bible.plot && after.bible.characters == work.bible.characters &&
                           after.pages[0]->name_ok == page->name_ok && after.pages[0]->art_ok == page->art_ok &&
                           after.pages[0]->stage == page->stage && smart::same_panels(after.pages[0]->frames, page->frames) &&
                           after.type_styles == work.type_styles;  // (PC5 G-c review P1-1: the book's type styles are changed in the book)
    if (!same_book) throw ApplyError(prefix + "this op cannot be used inside smart object contents");
    work.luts = after.luts;
    work.papers = after.papers;
    work.brush_tips = after.brush_tips;  // (PC4: brushes@1's pictures, patterns@1's patterns the op kept)
    work.patterns = after.patterns;
    work.pattern_files = after.pattern_files;
    work.smart_files = after.smart_files;
    work.filter_files = after.filter_files;  // (filters@1, PC4 節 D: the files its smart filters were given — a displacement map)
    work.native_files = after.native_files;  // (psd-keep@1, PC4 F-d: the blocks a PSD read into the contents kept)
    work.smart_contents = after.smart_contents;
    work.features = after.features;
    work.studio = after.studio;
    work.edit_contents(id).page = after.pages[0];
    smart::renew_containers(work, id);  // (PC3 A1: contents showing them — a nested smart object's — are drawn again too)
    for (const std::size_t at : smart::pages_using(work, id)) {  // (the pages showing them look different now)
        if (!work.is_deferred(at)) (void)work.edit_page(at);
    }
    try {
        smart::validate_smart(work);  // (contents that would show themselves)
    } catch (const Error& error) {
        throw ApplyError(prefix + error.what());
    }
    for (const Json& warning : result.warnings) warnings.push_back(prefix + "(in the smart object contents " + id + ") " + py_str(warning));
    for (const Json& item : result.results) {
        Json report = item;
        report.erase("index");
        report.erase("op");
        return report;
    }
    return std::nullopt;
}

}  // namespace

ApplyResult CommandBus::apply(const Document& doc, const Json& ops_in, const Actor& actor, bool dry_run) const {
    if (!ops_in.is_array()) throw ApplyError("ops must be a JSON array");
    ApplyResult result;
    // (Python looks at ops[0].get("op") first: a lone op that is not an object stops it there)
    if (ops_in.size() == 1 && !ops_in[0].is_object()) {
        throw ApplyError("AttributeError: '" + py_type_name(ops_in[0]) + "' object has no attribute 'get'", "python_error");
    }
    if (ops_in.size() == 1 && is_op(ops_in[0], "undo")) {
        // Python undoes the session's own changes here; a book just read has none. (Saved changes are undone with
        // `genko undo`, from the journal; `genko apply` gives this op to it.)
        if (!dry_run) throw ApplyError("nothing to undo", "nothing_to_undo");
        result.doc = doc;
        result.applied.push_back("undo");
        result.has_warnings = false;
        result.journal_ops = Json::array({Json::object({{"op", "undo"}})});
        return result;
    }

    // for_pages: the same ops page by page, expanded against the book as it was given, each then checked like any other
    Json ops = ops_in;
    if (std::any_of(ops_in.begin(), ops_in.end(), [](const Json& op) { return op.is_object() && is_op(op, "for_pages"); })) {
        Json expanded = Json::array();
        for (std::size_t i = 0; i < ops_in.size(); ++i) {
            const Json& op = ops_in[i];
            if (!(op.is_object() && is_op(op, "for_pages"))) {
                expanded.push_back(op);
                continue;
            }
            const std::string prefix = "ops[" + std::to_string(i) + "] for_pages: ";
            try {
                for (Json& item : expand_for_pages(doc, op)) expanded.push_back(std::move(item));
            } catch (const OpError& error) {
                throw ApplyError(prefix + error.what());
            } catch (const PyValueError& error) {
                // (Python lets it through apply_ops; its command line prints the message alone)
                throw ApplyError(error.what(), "python_error");
            } catch (const PyUncaught& error) {
                throw ApplyError(prefix + error.type() + ": " + error.what(), "python_error");
            } catch (const Error& error) {
                // (a TypeError: Python lets it through apply_ops, and its command line stops with a traceback)
                throw ApplyError(prefix + "TypeError: " + error.what(), "python_error");
            }
        }
        ops = std::move(expanded);
    }

    // (PC5 G-0: questions — OpRegistry::add_query — asked alone, as a dry run: never with ops that change the book)
    const auto question = [&](const Json& op) { return registry_.is_query(op); };  // (PC5 G-c: by its arguments too)
    const auto questions = static_cast<std::size_t>(std::count_if(ops.begin(), ops.end(), question));
    if (questions > 0 && questions < ops.size()) {
        for (std::size_t i = 0; i < ops.size(); ++i) {
            if (!question(ops[i])) continue;
            const std::string name = ops[i]["op"].get<std::string>();
            throw ApplyError("ops[" + std::to_string(i) + "] " + name + ": " + name + " is a question: ask it alone, not with ops that change the book");
        }
    }
    const bool asking = questions > 0 && questions == ops.size();

    read_as_touched_pages_does(ops);
    if (!asking) {
        refuse_unread_pages(doc, ops);
    } else if (!doc.deferred.empty()) {  // (PC5 G-c review P3-7: questions change no page — asked unless of a page not read yet)
        for (const Json& op : ops) {
            if (get(op, "page") == nullptr) continue;
            try {
                if (doc.is_deferred(require_page(doc, op))) throw ApplyError("the book's pages are still being read: try again in a moment", "page_not_loaded");
            } catch (const OpError&) {  // (no such page: the op says so)
            }
        }
    }
    Document work = doc;  // (the pages stay shared until an op changes one)
    std::vector<char> channels(ops.size(), 0);  // (channels@1: the ops whose "channel" named a channel or plate of their page)
    std::vector<std::string> notes;             // (PC4: what the ops said they did not use, OpContext::notes)
    for (std::size_t i = 0; i < ops.size(); ++i) {
        Json& op = ops[i];
        if (!op.is_object()) throw ApplyError("ops[" + std::to_string(i) + "] must be an object");
        const Json* name = get(op, "op");
        const std::string name_text = name != nullptr ? py_str(*name) : std::string("None");
        const std::string prefix = "ops[" + std::to_string(i) + "] " + name_text + ": ";
        // The op as it is applied: with its area resolved it is a copy (Python's {**op, "area": …}); the journal and
        // the unknown-key warnings keep the op as it was given.
        Json resolved;
        Json* current = &op;
        std::optional<Json> report;
        // (smart-objects@1: an op on a smart object's page; PC4 F-e's set_camera_raw names a RAW file's contents to develop
        // again, an op of the book's own)
        if (get(op, "contents") != nullptr && name_text != "set_camera_raw") {
            report = apply_in_contents(*this, work, op, actor, dry_run, result.warnings, prefix, name_text);
        } else try {
            if (const Json* area = get(op, "area"); area != nullptr && area_needs_resolving(*area)) {
                const std::size_t at = require_page(work, op);
                if (!registry_.area_resolver()) {
                    not_yet_ported("an area of this kind (rect, ellipse, layer, color, all, saved, union, intersect, "
                                   "subtract, invert, grow_mm, feather_mm) is resolved by the drawing ops "
                                   "(render::ops_registry)");
                }
                resolved = op;
                resolved["area"] = registry_.area_resolver()(work, at, *area);
                current = &resolved;
            }
            const Json& seen = *current;
            channels[i] = channel_target(work, seen).has_value() ? 1 : 0;
            if (name != nullptr) require_hashable(*name);  // (Python looks the name up in sets of ops)
            check_page_lock(work, *current, actor);
            if (work.strict_gates) check_strict(work, *current, actor);
            const bool lock_op = is_op(*current, "lock_page") || is_op(*current, "unlock_page");
            if (!lock_op) {  // (lock_page and unlock_page took effect in check_page_lock)
                if (name == nullptr || !py_truthy(*name)) throw OpError("op is required");
                const OpFunction* function = name->is_string() ? registry_.find(name->get_ref<const std::string&>()) : nullptr;
                if (function == nullptr) {
                    // (undo is an op only on its own: in a batch Python does not know it)
                    if (schema_of(seen) != nullptr && !is_op(seen, "undo")) not_yet_ported(name_text + " is not in the C++ build yet");
                    throw OpError("unknown op: " + name_text);
                }
                // (layer-locks@1, PC5 I-a: the layers locked with すべてをロック before the op — kept as they were after it)
                const std::vector<LockedLayer> locked = locked_layers(work);
                // (PC6, the review's P1-1 and P2-1: strict_gates looked at after the op too — an approved name's layout,
                // a printed layer drawn on before the name)
                const bool strict = work.strict_gates;
                const std::vector<PagePtr> approved =
                    strict && !actor.can_approve() && name_text != "set_page_spec" ? pages_named(work, true) : std::vector<PagePtr>();
                const bool drawing = strict && pixel_tool_op(name_text);
                const std::vector<PagePtr> unnamed = drawing ? pages_named(work, false) : std::vector<PagePtr>();
                const auto contents_before = drawing ? work.smart_contents : decltype(work.smart_contents)();
                OpContext context{work, *current, actor};
                (*function)(context);
                check_locked_layers(locked, work, *current);
                check_approved_layouts(approved, work);
                check_unnamed_drawing(unnamed, contents_before, work, name_text);
                settle_blend_channels(work);  // (blend-channels@1: a page whose mode changed blends every channel again)
                validate_color_document(work);
                try {
                    validate_ink_document(work);  // (color-mode@1: what an op leaves on a CMYK or Lab page)
                    validate_color_model(work);   // (color-model@1: an RGB page's mode)
                    validate_channels(work);      // (channels@1: a page's alpha and spot channels)
                    validate_adjustments(work);   // (adjustments@1: a correction's native and own kinds)
                    smart::validate_smart(work);  // (smart-objects@1: a smart object, its contents; no pixels drawn on it)
                    validate_masks(work);         // (masks@1, PC3: a mask's settings, a page's Quick Mask)
                    vector::validate_vector(work);  // (PC3: vector@1, pen-shapes@1, transform@1, page-spec@1)
                    validate_pattern_fills(work);   // (patterns@1, PC4 E3: no fill names a pattern the book does not keep)
                    validate_layer_styles(work);    // (layer-styles@1, PC4 E6: a style in its normal form, on a layer that takes one)
                    type_text::validate_type(work);  // (type@1, PC5 G-0: a record in its normal form; a type layer draws its text alone)
                    validate_groups(work);  // (groups@1, PC5 I-b: a group on a folder only, pass_through a group's only)
                    validate_variables(work);  // (variables@1, PC5 I-d: the book's variables in their normal form)
                    validate_layer_basics(work);  // (blend-channels@1, PC5 I-a: a flag for each colour channel of the page)
                    validate_artboards(work);  // (artboards@1, PC5 I-c: an artboard well formed, never a cover's or a spread's)
                } catch (const Error& error) {
                    if (error.code() == "not_yet_ported") throw;
                    throw OpError(error.what());
                }
                report = std::move(context.report);
                for (const std::string& note : context.notes) notes.push_back("ops[" + std::to_string(i) + "] " + name_text + ": " + note);
            }
        } catch (const ApplyError&) {
            throw;
        } catch (const OpError& error) {
            throw ApplyError(prefix + error.what() + usage(*current, channels[i]));
        } catch (const OpKeyError& error) {
            throw ApplyError(prefix + "not found: " + error.what() +
                             " (a key the op needs, or an id the book does not have)" + usage(*current, channels[i]));
        } catch (const PyUncaught& error) {
            // (a traceback's last line: the exception's type alone when it has no message)
            const std::string what = error.what();
            throw ApplyError(prefix + error.type() + (what.empty() ? std::string() : ": " + what), "python_error");
        } catch (const Error& error) {
            if (error.code() == "not_yet_ported") throw ApplyError(prefix + error.what(), "not_yet_ported");
            throw ApplyError(prefix + "a value of the wrong type (" + error.what() + ")" + usage(*current, channels[i]));
        }
        result.applied.push_back(name_text);
        // (Python: op.pop("_report") — what the op reported, or the key as it was given)
        if (const auto given = current->find("_report"); given != current->end()) {
            if (!report) report = *given;
            current->erase(given);
        }
        if (report && py_truthy(*report)) {
            if (!report->is_object()) {
                throw ApplyError(prefix + "TypeError: '" + py_type_name(*report) + "' object is not a mapping", "python_error");
            }
            Json item = Json::object();
            item["index"] = static_cast<std::int64_t>(i);
            item["op"] = name_text;
            for (const auto& [key, value] : report->items()) item[key] = value;
            result.results.push_back(std::move(item));
        }
    }
    refuse_changed_unread_pages(doc, work);
    for (auto& warning : validate_document(work)) result.warnings.push_back(std::move(warning));
    for (auto& warning : unknown_key_warnings(ops, channels)) result.warnings.push_back(std::move(warning));
    for (std::string& note : notes) result.warnings.push_back(std::move(note));
    if (asking) {  // (questions: the book as it was given, nothing to journal)
        result.unchanged = true;
        result.doc = doc;
        return result;
    }
    for (const Json& op : ops) result.journal_ops.push_back(journal_op(op));
    result.doc = std::move(work);
    return result;
}

}  // namespace genko::core
