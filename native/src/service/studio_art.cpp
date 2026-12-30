// StudioService's art tools (Python's genko/studio/service.py: render … upscale, import_image): previews, generation
// requests and their guides, imports, candidates, adoption with enlargement, reported regions, the finishing pass and
// Genko's own image steps.

#include <algorithm>
#include <limits>
#include <cmath>
#include <exception>

#include "core/actor.hpp"
#include "core/base64.hpp"
#include "core/command_bus.hpp"
#include "core/error.hpp"
#include "core/frames.hpp"
#include "core/ops_util.hpp"
#include "core/paths.hpp"
#include "core/placement.hpp"
#include "core/pyconv.hpp"
#include "core/pynum.hpp"
#include "core/pyops.hpp"
#include "formats/pillow_save.hpp"
#include "render/draw.hpp"
#include "render/filters.hpp"
#include "render/matting.hpp"
#include "render/page.hpp"
#include "render/placed.hpp"
#include "render/png.hpp"
#include "render/raster_ops.hpp"
#include "render/segment/segment.hpp"
#include "render/selection_ext.hpp"
#include "render/text/fonts.hpp"
#include "service/atari.hpp"
#include "service/book.hpp"
#include "service/briefs.hpp"
#include "service/figure_guide.hpp"
#include "service/finish.hpp"
#include "service/genreq.hpp"
#include "service/guide.hpp"
#include "service/importer.hpp"
#include "service/jobs.hpp"
#include "service/preflight.hpp"
#include "service/preview.hpp"
#include "service/service_util.hpp"
#include "service/sheets.hpp"
#include "service/studio_service.hpp"
#include "service/upscale.hpp"
#include "storage/asset_store.hpp"
#include "storage/fsutil.hpp"
#include "studio/files.hpp"
#include "studio/state.hpp"

namespace genko::service {

using core::Num;
using core::py_get;
using core::py_str;
using core::py_truthy;

namespace {

constexpr std::int64_t kMaxImagePixels = 120'000'000;  // ops.MAX_IMAGE_PIXELS
constexpr std::uintmax_t kMaxImportBytes = 64ULL * 1024 * 1024;

// (name-lines: the rough of a name is lines) What an agent is told when it would bring a picture into a page whose name
// is not approved yet: the rough is drawn on the name layer as lines, the pictures come after the name is approved.
constexpr std::string_view kRoughIsLines =
    "ラフはネームのレイヤーに線で描く（apply_ops で add_mannequin・add_figure の人形を trace_prims の kind pencil で線にし、"
    "物や背景は add_shape、ほかの線は add_stroke）。画像はネームの承認の後、作画で使う";

// An agent (one who cannot approve) on a page of an agents' book whose name is not approved yet.
bool before_the_name(const std::string& actor, const core::Document& doc, const core::Page& page) {
    return !core::can_approve(actor) && core::gated(doc) && !core::page_named_or_autonomy(doc, page);
}

const char* const kStandingNotes[] = {"composition と pose は構図の参考。線をなぞらせる必要はない", "画像に文字・フキダシ・効果音を描かせない。台詞は Genko が描く"};

int clamp_dpi(double value, int low, int high) {
    if (std::isnan(value)) throw core::PyValueError("cannot convert float NaN to integer");
    if (std::isinf(value)) throw core::PyUncaught("OverflowError", "cannot convert float infinity to integer");
    return static_cast<int>(std::max<double>(low, std::min<double>(high, std::trunc(value))));
}

// max_px / (length_mm / 25.4)
double per_inch(const Json& max_px, const Num& length_mm) {
    const double inches = (length_mm / Num(25.4)).value();
    if (inches == 0.0) throw core::PyUncaught("ZeroDivisionError", "float division by zero");
    return core::to_num(max_px).value() / inches;
}

const core::Frame& frame_or_apply_error(const core::Page& page, const Json& page_index, const Json& frame_id) {
    try {
        return briefs::find_frame(page, Json(py_str(frame_id)));
    } catch (const core::PyUncaught& e) {
        if (e.type() != "KeyError" && e.type() != "IndexError") throw;
        std::string ids;
        for (const core::Frame* f : page.leaf_frames()) ids += (ids.empty() ? "" : ", ") + f->id;
        throw core::ApplyError(py_str(page_index) + " ページにコマ " + py_str(frame_id) + " はない（このページのコマ: " + ids + "）");
    }
}

}  // namespace

// _render_kind(episode, project, page_index, frame_id, kind, candidate_id, max_px): the PNG and its label.
std::pair<std::string, std::string> render_kind(const core::Document& doc, const fs::path& project, const Json& page_index, const Json& frame_id,
                                                const Json& kind, const Json& candidate_id, const Json& max_px) {
    const double side = core::to_num(max_px).value();
    const auto exact_px = [side](double aspect) {
        // previews keep the exact aspect (the request sizes are rounded to 64 for image tools)
        const int width = std::max(16, static_cast<int>(core::py_round_int(std::pow(side * side / 2 * aspect, 0.5))));
        return std::array<int, 2>{width, std::max(16, static_cast<int>(core::py_round_int(width / aspect)))};
    };
    const auto at = page_at(doc, page_index);
    if (!at) throw core::ApplyError(py_str(page_index) + " ページはない");
    const core::Page& page = doc.page(*at);
    const core::Frame& frame = frame_or_apply_error(page, page_index, frame_id);
    const Json panel = frame.panel && py_truthy(*frame.panel) ? *frame.panel : Json::object();
    render::Image image;
    std::string label;
    if (core::py_equals(kind, Json("compare"))) {
        const Json cand_id = py_truthy(candidate_id) ? candidate_id : py_get(util::or_dict(py_get(panel, "adopted")), "art");
        Json cand;
        for (const Json& c : core::iterate(py_get(panel, "candidates", Json::array()))) {
            if (core::py_equals(util::item(c, "id"), cand_id)) {
                cand = c;
                break;
            }
        }
        if (cand.is_null()) throw core::ApplyError("候補 " + py_str(cand_id) + " はない");
        const auto data = storage::AssetStore(project).get_bytes(py_str(util::item(cand, "asset")), ".png");
        if (!data) throw core::ApplyError("候補 " + py_str(cand_id) + " の画像が assets/ に無い");
        const double pad = core::to_float(py_get(util::or_dict(py_get(cand, "mapping")), "pad_mm", Json(0.0)));
        const double aspect = (frame.rect.width.value() + 2 * pad) / (frame.rect.height.value() + 2 * pad);
        const guide::GenBox box = guide::GenBox::for_frame(frame, pad, exact_px(aspect));
        image = guide::compare(open_picture(*data), page, frame, box);
        label = "compare_" + frame.id + "_" + py_str(cand_id);
    } else if (core::is_one_of(kind, {"guide:composition", "guide:pose", "guide:keepout"})) {
        const double aspect = (frame.rect.width.value() + 2 * genreq::kPadMm) / (frame.rect.height.value() + 2 * genreq::kPadMm);
        const guide::GenBox box = guide::GenBox::for_frame(frame, genreq::kPadMm, exact_px(aspect));
        const std::string name = kind.get<std::string>().substr(6);
        image = name == "keepout" ? guide::keepout(doc, page, frame, box) : name == "pose" ? guide::pose(page, frame, box) : guide::composition(page, frame, box);
        label = name + "_" + frame.id;
    } else if (core::is_one_of(kind, {"guide:figures", "guide:regions"})) {  // (SPEC FIGURE-03: the people's guides)
        const double aspect = (frame.rect.width.value() + 2 * genreq::kPadMm) / (frame.rect.height.value() + 2 * genreq::kPadMm);
        const guide::GenBox box = guide::GenBox::for_frame(frame, genreq::kPadMm, exact_px(aspect));
        const figure_guide::View view = figure_guide::view_of({box.x, box.y, box.width, box.height}, box.px, false);
        const std::vector<Json> people = figure_guide::panel_prims(page, frame);
        const bool regions = core::py_equals(kind, Json("guide:regions"));
        if (!regions) {
            image = figure_guide::figures(page, people, view);
        } else if (!people.empty()) {
            image = figure_guide::regions(page, people, view);
        } else {
            const std::array<core::Num, 4> rect{frame.rect.x, frame.rect.y, frame.rect.width, frame.rect.height};
            std::vector<figure_guide::Place> cast = figure_guide::cast_places(panel, rect);
            if (cast.size() < 2) cast.clear();  // (as the request: one person has no regions)
            image = figure_guide::place_regions(cast, view);
        }
        label = (regions ? "regions_" : "figures_") + frame.id;
    } else if (core::py_equals(kind, Json("grid01"))) {
        const Json cand_id = py_truthy(candidate_id) ? candidate_id : py_get(util::or_dict(py_get(panel, "adopted")), "art");
        Json cand;
        for (const Json& c : core::iterate(py_get(panel, "candidates", Json::array()))) {
            if (core::py_equals(util::item(c, "id"), cand_id)) {
                cand = c;
                break;
            }
        }
        if (cand.is_null()) throw core::ApplyError("候補 " + py_str(cand_id) + " はない");
        const auto data = storage::AssetStore(project).get_bytes(py_str(util::item(cand, "asset")), ".png");
        if (!data) throw core::ApplyError("候補 " + py_str(cand_id) + " の画像が assets/ に無い");
        image = open_picture(*data).convert("RGB");
        const std::int64_t asked_grid = core::to_int(max_px);
        const int grid_edge = static_cast<int>(std::clamp<std::int64_t>(asked_grid, 64, 4096));
        image.thumbnail(render::Size{grid_edge, grid_edge});
        const int w = image.width();
        const int h = image.height();
        std::string px = image.tobytes();
        const auto blend_px = [&](int x, int y, int r, int g, int b, float a) {
            if (x < 0 || x >= w || y < 0 || y >= h) return;
            const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 3;
            px[idx] = static_cast<char>(static_cast<unsigned char>(std::clamp<int>(static_cast<int>(static_cast<unsigned char>(px[idx]) * (1.0f - a) + r * a), 0, 255)));
            px[idx + 1] = static_cast<char>(static_cast<unsigned char>(std::clamp<int>(static_cast<int>(static_cast<unsigned char>(px[idx + 1]) * (1.0f - a) + g * a), 0, 255)));
            px[idx + 2] = static_cast<char>(static_cast<unsigned char>(std::clamp<int>(static_cast<int>(static_cast<unsigned char>(px[idx + 2]) * (1.0f - a) + b * a), 0, 255)));
        };
        for (int step = 1; step < 20; ++step) {
            const bool major = (step % 2) == 0;
            const int gx = std::clamp(static_cast<int>(core::py_round_int(w * (step / 20.0))), 0, w - 1);
            const int gy = std::clamp(static_cast<int>(core::py_round_int(h * (step / 20.0))), 0, h - 1);
            for (int y = 0; y < h; ++y) {
                if (major) {
                    blend_px(gx + 1, y, 255, 255, 255, 0.65f);
                    blend_px(gx, y, 225, 35, 70, 0.78f);
                } else if ((y / 4) % 2 == 0) {
                    blend_px(gx, y, 40, 140, 230, 0.45f);
                }
            }
            for (int x = 0; x < w; ++x) {
                if (major) {
                    blend_px(x, gy + 1, 255, 255, 255, 0.65f);
                    blend_px(x, gy, 225, 35, 70, 0.78f);
                } else if ((x / 4) % 2 == 0) {
                    blend_px(x, gy, 40, 140, 230, 0.45f);
                }
            }
        }
        image = render::Image::frombytes("RGB", render::Size{w, h}, px);
        render::Draw draw(image);
        render::TrueTypeFonts fonts;
        const auto& font = fonts.load_default();
        for (int tenth = 1; tenth <= 9; ++tenth) {
            const std::string tag = "." + std::to_string(tenth);
            const double gx = w * (tenth / 10.0);
            const double gy = h * (tenth / 10.0);
            draw.rectangle(render::BoxF{gx - 7, 1, gx + 9, 13}, render::Ink{255, 255, 255});
            draw.text(render::PointD{gx - 6, 2}, render::text::u32(tag), font, render::Ink{200, 20, 50});
            draw.rectangle(render::BoxF{1, gy - 6, 17, gy + 6}, render::Ink{255, 255, 255});
            draw.text(render::PointD{2, gy - 5}, render::text::u32(tag), font, render::Ink{200, 20, 50});
        }
        label = "grid01_" + frame.id + "_" + py_str(cand_id);
    } else {
        throw core::ApplyError("kind は compare / grid01 / guide:composition / guide:pose / guide:keepout / guide:figures / guide:regions");
    }
    // (thumbnail only shrinks: an edge past an int's range is the int's end — the same picture, not a size cut to its
    // low bits)
    const std::int64_t asked = core::to_int(max_px);
    const int edge = static_cast<int>(std::clamp<std::int64_t>(asked, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
    image.thumbnail(render::Size{edge, edge});
    return {png(image), label};
}

namespace {

// _guide_sheet(pack): the request's guides side by side, long side 512 px.
std::optional<std::string> guide_sheet(const genreq::Pack& pack) {
    // (in colour when the people's guides are there, SPEC FIGURE-03; else grey as before)
    const bool colour = pack.files.count("guides/figures.png") != 0 || pack.files.count("guides/sketch2d.png") != 0 ||
                        pack.files.count("guides/regions.png") != 0;
    std::vector<render::Image> images;
    for (const char* name :
         {"guides/composition.png", "guides/pose.png", "guides/keepout.png", "guides/figures.png", "guides/sketch2d.png", "guides/regions.png"}) {
        if (pack.files.count(name) != 0) images.push_back(open_picture(pack.files.at(name)).convert(colour ? "RGB" : "L"));
    }
    if (images.empty()) return std::nullopt;
    const int h = std::min(256, images.front().height());
    std::vector<render::Image> thumbs;
    int total = 0;
    for (const render::Image& img : images) {
        thumbs.push_back(img.resize(render::Size{std::max(1, static_cast<int>(core::py_round_int(static_cast<double>(img.width()) * h / img.height()))), h}));
        total += thumbs.back().width();
    }
    render::Image sheet = colour ? render::Image::create("RGB", render::Size{total + 8 * (static_cast<int>(thumbs.size()) - 1), h}, render::Ink{200, 200, 200})
                                 : render::Image::create("L", render::Size{total + 8 * (static_cast<int>(thumbs.size()) - 1), h}, render::Ink(200));
    int x = 0;
    for (const render::Image& thumb : thumbs) {
        sheet.paste(thumb, render::Point{x, 0});
        x += thumb.width() + 8;
    }
    sheet.thumbnail(render::Size{512, 512});
    return png(sheet);
}

// _contact_sheet(project, items): up to 8 candidates as tiles with their ids.
std::optional<std::string> contact_sheet(const fs::path& project, const std::vector<Json>& items) {
    const storage::AssetStore store(project);
    std::vector<render::Image> tiles;
    render::TrueTypeFonts fonts;
    for (std::size_t i = 0; i < items.size() && i < 8; ++i) {
        const Json& cand = items[i];
        const auto data = store.get_bytes(py_str(util::item(cand, "asset")), ".png");
        if (!data) continue;
        render::Image img = open_picture(*data).convert("RGB");
        img.thumbnail(render::Size{192, 192});
        render::Image tile = render::Image::create("RGB", render::Size{192, 208}, render::Ink{255, 255, 255});
        tile.paste(img, render::Point{(192 - img.width()) / 2, 16 + (192 - img.height()) / 2});
        render::Draw draw(tile);
        draw.text(render::PointD{2, 2}, render::text::u32(py_str(util::item(cand, "id"))), fonts.load_default(), render::Ink{0, 0, 0});
        tiles.push_back(std::move(tile));
    }
    if (tiles.empty()) return std::nullopt;
    const int cols = std::min<int>(4, static_cast<int>(tiles.size()));
    const int rows = (static_cast<int>(tiles.size()) + cols - 1) / cols;
    render::Image sheet = render::Image::create("RGB", render::Size{cols * 196, rows * 212}, render::Ink{220, 220, 220});
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        sheet.paste(tiles[i], render::Point{static_cast<int>(i % static_cast<std::size_t>(cols)) * 196, static_cast<int>(i / static_cast<std::size_t>(cols)) * 212});
    }
    return png(sheet);
}

Json record_from_request(const Json& request) {
    const Json target = util::or_dict(py_get(request, "target"));
    Json kept = Json::object();
    for (const char* key : {"page", "page_id", "frame_id", "character_id", "location_id"}) {
        if (target.contains(key)) kept[key] = target[key];
    }
    return Json::object({{"id", util::item(request, "id")},
                         {"purpose", py_get(request, "purpose")},
                         {"mode", py_get(request, "mode")},
                         {"target", std::move(kept)},
                         {"brief_hash", py_get(request, "brief_hash")},
                         {"parent", py_get(request, "parent")},
                         {"tool", py_get(request, "tool")},
                         {"pad_mm", py_get(util::or_dict(py_get(request, "size")), "pad_mm", Json(0.0))}});
}

std::vector<Issue> joined(std::vector<Issue> a, const std::vector<Issue>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// base64.b64decode(text, validate=True) (Python 3.12's binascii.a2b_base64 in strict mode): nothing for text that is
// not base64.
std::optional<std::string> b64decode_validate(std::string_view text) {
    if (!text.empty() && text.front() == '=') return std::nullopt;  // (leading padding)
    int quad = 0;
    int pads = 0;
    bool padding = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '=') {
            padding = true;
            if (quad >= 2 && quad + ++pads >= 4) {
                if (i + 1 < text.size()) return std::nullopt;  // (data after the padding)
                return core::a2b_base64(text);
            }
            continue;
        }
        const bool digit = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '+' || ch == '/';
        if (!digit || padding) return std::nullopt;  // (only base64 data; no data in the middle of the padding)
        pads = 0;
        quad = (quad + 1) % 4;
    }
    if (quad != 0) return std::nullopt;  // (incorrect padding)
    return core::a2b_base64(text);
}

// _png(image) of a picture an agent brought in: a palette picture (a GIF, mode P) stored as Pillow stores it, a palette
// PNG; a mode Pillow does not write as PNG (PA) is Python's OSError.
std::string picture_png(const render::Image& image) {
    try {
        return png(image);
    } catch (const core::Error& error) {
        if (error.code() == "io") throw core::PyUncaught("OSError", error.what());
        throw;
    }
}

// Path(text).stem
std::string stem_of(const std::string& text) {
    const fs::path p = core::path_from_utf8(text);
    std::string name = core::path_to_utf8(p.filename());
    if (name.empty() || name == "." || name == "..") return name;
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) return name;
    return name.substr(0, dot);
}

}  // namespace

ToolResult StudioService::render(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const Json& page = a["page"];
    const Json& mode = a["mode"];
    if (!core::is_one_of(mode, {"name", "proof", "print"})) return fail("mode " + py_str(mode) + " はない（name / proof / print）", "bad_mode", "/mode");
    const Json& max_px = a["max_px"];
    const Json& frame_id = a["frame_id"];
    const Json& kind = a["kind"];
    if (py_truthy(a["layer_id"])) {
        const auto at = page_at(doc, page);
        if (!at) return fail(py_str(page) + " ページはない", "no_page", "/page");
        const core::Page& target = doc.page(*at);
        const core::Layer* layer = nullptr;
        for (const core::Layer& l : target.layers) {
            if (core::py_equals(Json(l.id), a["layer_id"])) {
                layer = &l;
                break;
            }
        }
        if (layer == nullptr) return fail(py_str(page) + " ページにレイヤー " + py_str(a["layer_id"]) + " はない", "no_layer", "/layer_id");
        const int dpi = clamp_dpi(per_inch(max_px, target.spec.height_mm), 36, 300);
        const render::Image alone = render::layer_image(target, *layer, dpi, &doc);
        render::Image paper = render::Image::create("RGBA", alone.size(), render::Ink{255, 255, 255, 255});
        paper.alpha_composite(alone);
        const std::string bytes = png(paper.convert("RGB"));
        // (C++: the id's "/" and "\\" written "_", and the file kept in the book — SPEC COMP-01a)
        const fs::path out =
            path / "studio" / "reviews" / core::path_from_utf8("p" + util::zero3(page) + "_layer_" + util::name_part(py_str(a["layer_id"])) + ".png");
        if (!util::inside(root_, out)) return fail("書き出し先が --root の外になる: " + util::path_text(out), "path_outside_root", "/layer_id");
        util::write_file(out, bytes);
        const std::string title = layer->title.empty() ? std::string(core::to_string(layer->role)) : layer->title;
        return ToolResult(true, Json::object({{"page", page}, {"layer_id", a["layer_id"]}, {"title", title}}), {}, {bytes}, {util::path_text(out)});
    }
    std::string bytes;
    std::string label;
    if (core::py_equals(kind, Json("atari"))) {
        const auto at = page_at(doc, page);
        if (!at) return fail(py_str(page) + " ページはない", "no_page", "/page");
        const core::Page& target = doc.page(*at);
        const int dpi = clamp_dpi(per_inch(max_px, target.spec.height_mm), 36, 200);
        bytes = png(atari::overlay_image(doc, target, dpi));
        label = "atari";
    } else if (py_truthy(kind)) {
        std::tie(bytes, label) = render_kind(doc, path, page, frame_id, kind, a["candidate_id"], max_px);
    } else {
        const auto draft = util::name_of(doc, page);
        bytes = preview(doc, page, mode.get<std::string>(), max_px, draft ? py_get(*draft, "name") : Json(), frame_id);
        label = py_truthy(frame_id) ? mode.get<std::string>() + "_" + py_str(frame_id) : mode.get<std::string>();
    }
    std::replace(label.begin(), label.end(), ':', '-');
    // (C++: the ids in the label — the candidate's, the frame's — with their "/" and "\\" written "_", and the file kept
    // in the book: Python writes wherever a "../" in an id leads — SPEC COMP-01a)
    const fs::path out = path / "studio" / "reviews" / core::path_from_utf8("p" + util::zero3(page) + "_" + util::name_part(label) + ".png");
    if (!util::inside(root_, out)) return fail("書き出し先が --root の外になる: " + util::path_text(out), "path_outside_root", "/");
    util::write_file(out, bytes);
    return ToolResult(true, Json::object({{"page", page}, {"mode", mode}, {"kind", kind}, {"frame_id", frame_id}}), {}, {bytes}, {util::path_text(out)});
}

Json StudioService::told_once(const fs::path& path, const Json& request) const {
    const fs::path marker = path / "studio" / "agents_told.json";
    std::vector<std::string> told;
    try {
        const Json given = core::parse_python_json(storage::read_file(marker), nullptr, core::ParseOptions{false, true});
        for (const Json& v : core::iterate(given)) {
            core::require_hashable(v);
            const std::string s = py_str(v);
            if (std::find(told.begin(), told.end(), s) == told.end()) told.push_back(s);
        }
    } catch (const core::PyTypeError&) {
        throw;
    } catch (const core::Error&) {  // (OSError, ValueError: told nothing yet)
        told.clear();
    }
    const std::string who = actor_.substr(0, actor_.find('/'));
    if (std::find(told.begin(), told.end(), who) == told.end()) {
        told.push_back(who);
        std::sort(told.begin(), told.end());
        Json list = Json::array();
        for (const std::string& t : told) list.push_back(t);
        try {
            fs::create_directories(marker.parent_path());
            storage::write_atomic(marker, studio::text_mode(core::dump_python(list, true)));
        } catch (const std::exception&) {
        }
        return request;
    }
    Json out = Json::object();
    for (const auto& [key, value] : request.items()) {
        if (key != "order_of_instructions" && key != "references_note") out[key] = value;
    }
    Json notes = Json::array();
    for (const Json& n : core::iterate(core::py_or(py_get(request, "notes_for_agent"), Json::array()))) {
        if (!(n == kStandingNotes[0]) && !(n == kStandingNotes[1])) notes.push_back(n);
    }
    out["notes_for_agent"] = std::move(notes);
    out["standing_notes"] = "最初の依頼と同じ注意（参照画像の順・構図は参考・文字を描かせない）は省いた。全部は dir の request.json にある";
    return out;
}

ToolResult StudioService::generation_request(const Json& a) {
    const fs::path path = project_path(a["project"]);
    Json purpose = a["purpose"];
    if (purpose.is_null()) purpose = py_truthy(a["character_id"]) ? "character_sheet" : py_truthy(a["location_id"]) ? "location" : "panel_art";
    const core::Document doc = load_episode(path);
    const Json& page = a["page"];
    if (core::is_one_of(purpose, {"panel_art", "draft"})) {
        const auto at = page_at(doc, page);
        if (!at) return fail(py_str(page) + " ページはない", "no_page", "/page");
        if (purpose == "panel_art" && !core::page_named_or_autonomy(doc, doc.page(*at))) {
            return fail(py_str(page) + " ページのネームが承認されていない（絵の依頼は承認後。" + std::string(kRoughIsLines) + "）", "name_not_approved",
                        "/page");
        }
        if (purpose == "draft" && !core::allow_draft_art(doc) && before_the_name(actor_, doc, doc.page(*at))) {
            return fail(py_str(page) + " ページのネームが承認されていない（承認の前のネームに画像の下描きは作らない。" + std::string(kRoughIsLines) + "）",
                        "name_not_approved", "/purpose");
        }
    }
    genreq::Pack pack;
    try {
        genreq::Options o;
        o.purpose = purpose;
        o.mode = a["mode"];
        o.page = page;
        o.frame_id = a["frame_id"];
        o.character_id = a["character_id"];
        o.location_id = a["location_id"];
        o.parent = a["parent"];
        o.tool = a["tool"];
        o.instruction = a["instruction"];
        o.regions = a["regions"];
        o.focus_character = a["focus_character"];
        if (a.contains("megapixels")) o.megapixels = a["megapixels"];
        pack = genreq::build(doc, path, o);
    } catch (const genreq::RequestError& exc) {
        return fail(exc.what(), "bad_request", exc.path());
    }
    const fs::path folder = genreq::write(pack, path);
    {
        Session session(path, actor_);
        const Json requests = core::py_or(py_get(session.doc().studio, "requests"), Json::object());
        const std::string id = pack.id();
        const bool known = requests.is_object() && requests.contains(id);
        if (!known || !core::py_equals(py_get(requests[id], "status"), Json("open"))) {
            // (asked again after its images came in: another round of the same request)
            session.apply(Json::array({Json::object({{"op", "open_request"}, {"request", genreq::record(pack)}})}), actor_);
            session.save(actor_);
        }
    }
    Json files = Json::object();
    for (const auto& [name, data] : pack.files) {
        (void)data;
        files[name] = util::path_text(folder / core::path_from_utf8(name));
    }
    const auto sheet = guide_sheet(pack);
    std::vector<std::string> images;
    if (sheet) images.push_back(*sheet);
    Json files_copy = files;
    return ToolResult(true, Json::object({{"request", told_once(path, pack.request)},
                                          {"dir", util::path_text(folder)},
                                          {"files", std::move(files)},
                                          {"pack_files", std::move(files_copy)},
                                          {"inbox", util::path_text(path / "studio" / "inbox" / core::path_from_utf8(pack.id()))}}),
                      {}, std::move(images));
}

ToolResult StudioService::page_requests(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const Json& page = a["page"];
    const auto at = page_at(doc, page);
    if (!at) return fail(py_str(page) + " ページはない", "no_page", "/page");
    const core::Page& target = doc.page(*at);
    if (!core::page_named_or_autonomy(doc, target)) {
        return fail(py_str(page) + " ページのネームが承認されていない（絵の依頼は承認後。" + std::string(kRoughIsLines) + "）", "name_not_approved",
                    "/page");
    }
    const bool only_pending = !a.contains("only_pending") || py_truthy(a["only_pending"]);
    const Json mode = a.contains("mode") && py_truthy(a["mode"]) ? a["mode"] : Json("new");
    const auto leaves = target.leaf_frames();
    std::vector<genreq::Pack> packs;
    Json entries = Json::array();
    for (std::size_t idx = 0; idx < leaves.size(); ++idx) {
        const core::Frame* f = leaves[idx];
        const Json panel = f->panel && py_truthy(*f->panel) ? *f->panel : Json::object();
        const Json status = py_get(panel, "status", Json("empty"));
        if (status == Json("skip")) continue;
        if (only_pending && mode == Json("new") && status == Json("adopted")) continue;
        genreq::Pack pack;
        try {
            genreq::Options o;
            o.purpose = "panel_art";
            o.mode = mode;
            o.page = page;
            o.frame_id = f->id;
            o.tool = a["tool"];
            if (a.contains("megapixels")) o.megapixels = a["megapixels"];
            const Json adopted = util::or_dict(py_get(panel, "adopted"));
            if (mode != Json("new") && core::truthy_at(adopted, "art")) o.parent = adopted["art"];
            pack = genreq::build(doc, path, o);
        } catch (const genreq::RequestError& exc) {
            return fail(exc.what(), "bad_request", exc.path());
        }
        const fs::path folder = genreq::write(pack, path);
        Json files = Json::object();
        for (const auto& [fname, data] : pack.files) {
            (void)data;
            files[fname] = util::path_text(folder / core::path_from_utf8(fname));
        }
        entries.push_back(Json::object({{"slot", static_cast<std::int64_t>(idx + 1)},
                                        {"frame_id", f->id},
                                        {"request_id", pack.id()},
                                        {"request", told_once(path, pack.request)},
                                        {"dir", util::path_text(folder)},
                                        {"files", std::move(files)},
                                        {"inbox", util::path_text(path / "studio" / "inbox" / core::path_from_utf8(pack.id()))}}));
        packs.push_back(std::move(pack));
    }
    if (!packs.empty()) {
        Session session(path, actor_);
        const Json requests = core::py_or(py_get(session.doc().studio, "requests"), Json::object());
        Json batch_ops = Json::array();
        for (const genreq::Pack& pack : packs) {
            const std::string id = pack.id();
            const bool known = requests.is_object() && requests.contains(id);
            if (!known || !core::py_equals(py_get(requests[id], "status"), Json("open"))) {
                batch_ops.push_back(Json::object({{"op", "open_request"}, {"request", genreq::record(pack)}}));
            }
        }
        if (!batch_ops.empty()) {
            session.apply(batch_ops, actor_);
            session.save(actor_);
        }
    }
    return ToolResult(true, Json::object({{"page", page}, {"count", static_cast<std::int64_t>(entries.size())}, {"requests", std::move(entries)}}));
}

ToolResult StudioService::import_images(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const Json& request_id = a["request_id"];
    const auto request = studio::read_request(path, py_str(request_id));
    if (!request) return fail("依頼 " + py_str(request_id) + " はない（generation_request で作る）", "no_request", "/request_id");
    Json items;
    std::optional<render::Image> first;
    try {
        std::tie(items, first) = importer::prepare(path, *request, a["images"]);
    } catch (const importer::ImportError& exc) {
        return fail(exc.what(), "import_failed", exc.path());
    }
    core::Document doc;
    {
        Session session(path, actor_);
        const Json requests = core::py_or(py_get(session.doc().studio, "requests"), Json::object());
        core::require_hashable(request_id);
        if (!(request_id.is_string() && requests.is_object() && requests.contains(request_id.get<std::string>()))) {
            session.apply(Json::array({Json::object({{"op", "open_request"}, {"request", record_from_request(*request)}})}), actor_);
        }
        session.apply(Json::array({Json::object({{"op", "import_candidates"}, {"request_id", request_id}, {"candidates", items}})}), actor_);
        session.save(actor_);
        doc = session.doc();
    }
    Json ids = Json::array();
    Json metrics = Json::object();
    for (const Json& i : items) {
        ids.push_back(i["id"]);
        metrics[i["id"].get<std::string>()] = i["metrics"];
    }
    std::vector<std::string> shown;
    const Json target = util::or_dict(py_get(*request, "target"));
    if (py_truthy(a["preview"]) && first && core::truthy_at(target, "frame_id")) {
        try {
            shown.push_back(render_kind(doc, path, Json(core::to_int(util::item(target, "page"))), target["frame_id"], Json("compare"), ids[0], Json(512)).first);
        } catch (const core::ApplyError&) {
        }
    }
    return ToolResult(true, Json::object({{"request_id", request_id}, {"candidates", std::move(ids)}, {"metrics", std::move(metrics)}}), {}, std::move(shown));
}

ToolResult StudioService::candidates(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const Json& character_id = a["character_id"];
    const Json& location_id = a["location_id"];
    std::vector<Json> items;
    Json adopted = Json::object();
    if (py_truthy(character_id) || py_truthy(location_id)) {
        const char* bucket = py_truthy(character_id) ? "character_candidates" : "location_candidates";
        const Json owner = py_truthy(character_id) ? character_id : location_id;
        const Json all = util::or_dict(py_get(doc.studio, bucket));
        core::require_hashable(owner);
        if (owner.is_string() && all.contains(owner.get<std::string>())) items = core::iterate(all[owner.get<std::string>()]);
    } else {
        const auto at = page_at(doc, a["page"]);
        if (!at) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
        const core::Page& target = doc.page(*at);
        Json panel;
        try {
            const Json wanted_frame(py_str(a["frame_id"]));
            const core::Frame& frame = briefs::find_frame(target, wanted_frame);
            panel = frame.panel && py_truthy(*frame.panel) ? *frame.panel : Json::object();
        } catch (const core::PyUncaught& e) {
            if (e.type() != "KeyError" && e.type() != "IndexError") throw;
            std::string ids;
            for (const core::Frame* f : target.leaf_frames()) ids += (ids.empty() ? "" : ", ") + f->id;
            return fail("コマ " + py_str(a["frame_id"]) + " はない（" + py_str(a["page"]) + " ページのコマ: " + ids + "）", "no_frame", "/frame_id");
        }
        items = core::iterate(py_get(panel, "candidates", Json::array()));
        adopted = core::py_or(py_get(panel, "adopted"), Json::object());
    }
    std::vector<Json> rows;
    for (const Json& cand : items) {
        const Json origin = util::or_dict(py_get(cand, "origin"));
        const Json id = util::item(cand, "id");
        Json as = Json::array();
        for (const auto& [key, value] : adopted.items()) {
            if (core::py_equals(value, id)) as.push_back(key);
        }
        Json shown_origin = Json::object();
        for (const char* key : {"kind", "tool_id", "model"}) {
            if (core::truthy_at(origin, key)) shown_origin[key] = origin[key];
        }
        rows.push_back(Json::object({{"id", id}, {"status", py_get(cand, "status")}, {"adopted_as", std::move(as)}, {"px", py_get(cand, "px")},
                                     {"mode", py_get(cand, "mode")}, {"parent", py_get(cand, "parent")}, {"request", py_get(cand, "request")},
                                     {"stale", py_get(cand, "stale", Json(false))}, {"review", py_get(cand, "review")},
                                     {"metrics", py_get(cand, "metrics")}, {"origin", std::move(shown_origin)}}));
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Json& x, const Json& y) {
        const Json rx = py_get(core::py_or(x["metrics"], Json::object()), "rank", Json(0));
        const Json ry = py_get(core::py_or(y["metrics"], Json::object()), "rank", Json(0));
        if (core::py_less(rx, ry)) return true;
        if (core::py_less(ry, rx)) return false;
        return core::py_less(x["id"], y["id"]);
    });
    const auto sheet = contact_sheet(path, items);
    std::vector<std::string> images;
    if (sheet) images.push_back(*sheet);
    return ToolResult(true, Json::object({{"candidates", Json(rows)}}), {}, std::move(images));
}

ToolResult StudioService::review_candidates(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    std::vector<Json> cast;
    if (const auto at = page_at(doc, a["page"])) {
        try {
            const Json wanted_frame(py_str(a["frame_id"]));
            const core::Frame& frame = briefs::find_frame(doc.page(*at), wanted_frame);
            const Json panel = frame.panel && py_truthy(*frame.panel) ? *frame.panel : Json::object();
            for (const Json& c : core::iterate(py_get(panel, "characters", Json::array()))) {
                if (c.is_object()) cast.push_back(c);
            }
        } catch (const core::PyUncaught& e) {
            if (e.type() != "KeyError" && e.type() != "IndexError") throw;
        }
    }
    const std::vector<Json> reviews = core::iterate(core::py_or(a["reviews"], Json::array()));
    for (std::size_t i = 0; i < reviews.size(); ++i) {
        const Json checks = reviews[i].is_object() ? py_get(reviews[i], "checks") : Json();
        if (cast.empty()) continue;
        const std::string where = "/reviews/" + std::to_string(i) + "/checks";
        if (!checks.is_object()) {
            return fail("人物のいるコマの評価には checks {likeness（設定画に似ているか 0〜1）, hands（ok / broken / none）, "
                        "text（絵の中の文字 none / some）, cut（顔・手・頭が枠で切れる none / some）} が要る",
                        "checks_required", where);
        }
        const std::pair<const char*, std::vector<std::string>> wanted[] = {
            {"likeness", {}}, {"hands", {"ok", "broken", "none"}}, {"text", {"none", "some"}}, {"cut", {"none", "some"}}};
        for (const auto& [key, allowed] : wanted) {
            const Json value = py_get(checks, key);
            bool good = false;
            if (allowed.empty()) {
                good = value.is_number() || value.is_boolean() ? (0 <= core::to_float(value) && core::to_float(value) <= 1) : false;
            } else {
                good = value.is_string() && std::find(allowed.begin(), allowed.end(), value.get<std::string>()) != allowed.end();
            }
            if (!good) {
                std::string listed;
                for (const std::string& v : allowed) listed += (listed.empty() ? "" : " / ") + v;
                return fail(std::string("checks.") + key + " が無いか値が違う（" + (allowed.empty() ? std::string("0〜1") : listed) + "）", "checks_invalid",
                            where + "/" + key);
            }
        }
    }
    return ops(a["project"], Json::array({Json::object({{"op", "review_candidates"}, {"page", a["page"]}, {"frame_id", a["frame_id"]}, {"reviews", a["reviews"]}})}));
}

ToolResult StudioService::adopt(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const Json& candidate_id = a["candidate_id"];
    const Json& location_id = a["location_id"];
    if (py_truthy(location_id)) {
        const core::Document doc = load_episode(path);
        Json cand;
        const Json all = util::or_dict(py_get(doc.studio, "location_candidates"));
        core::require_hashable(location_id);
        if (location_id.is_string() && all.contains(location_id.get<std::string>())) {
            for (const Json& c : core::iterate(all[location_id.get<std::string>()])) {
                if (core::py_equals(util::item(c, "id"), candidate_id)) {
                    cand = c;
                    break;
                }
            }
        }
        if (cand.is_null()) return fail("場所 " + py_str(location_id) + " の候補 " + py_str(candidate_id) + " はない", "no_candidate", "/candidate_id");
        return ops(a["project"], Json::array({Json::object({{"op", "attach_reference"}, {"target", Json::object({{"location_id", location_id}})},
                                                             {"asset", util::item(cand, "asset")}, {"kind", "reference"}})}));
    }
    Json page = a["page"];
    Json frame_id = a["frame_id"];
    if (page.is_null() || !py_truthy(frame_id)) {  // (the candidate says where it belongs)
        const core::Document doc = load_episode(path);
        bool found = false;
        for (const auto& pg : doc.pages) {
            for (const core::Frame* fr : pg->leaf_frames()) {
                const Json panel = fr->panel && py_truthy(*fr->panel) ? *fr->panel : Json::object();
                for (const Json& c : core::iterate(py_get(panel, "candidates", Json::array()))) {
                    if (core::py_equals(py_get(c, "id"), candidate_id)) found = true;
                }
                if (found) {
                    page = pg->index.json();
                    frame_id = fr->id;
                    break;
                }
            }
            if (found) break;
        }
        if (!found) return fail("候補 " + py_str(candidate_id) + " はどのコマにも無い", "no_candidate", "/candidate_id");
    }
    const Json& to = a["to"];
    Json op = Json::object({{"op", "adopt_candidate"}, {"page", page}, {"frame_id", frame_id}, {"candidate_id", candidate_id}, {"to", to}});
    for (const char* key : {"fit", "offset_mm", "scale", "above_frames", "clip_to"}) {
        if (a.contains(key) && !a[key].is_null()) op[key] = a[key];
    }
    ToolResult result = ops(a["project"], Json::array({op}));
    if (!result.ok) return result;
    Json steps = Json::array({Json::object({{"step", "adopt"}, {"ok", true}, {"candidate_id", candidate_id}})});
    Json final_id = candidate_id;
    Json dpi = Json::object();
    std::vector<Issue> extra;
    Json now;
    double wanted = 0.0;
    bool has_wanted = false;
    const auto stop = [&steps](const char* step, const ToolResult& failed) {
        steps.push_back(Json::object({{"step", step}, {"ok", false}}));
        Json data = Json::object({{"steps", steps}, {"stopped_at", step}});
        for (const auto& [key, value] : failed.data.items()) data[key] = value;
        return ToolResult(false, std::move(data), failed.issues);
    };
    const bool upscale_on = py_truthy(a["upscale"]);
    if (core::py_equals(to, Json("art"))) {  // (the resolution is told whether it is enlarged or not)
        const core::Document doc = load_episode(path);
        // (the page another writer took away since the candidate was adopted: Python's next() stops with StopIteration)
        const auto found = page_at(doc, page);
        if (!found) return fail(py_str(page) + " ページはない", "no_page", "/page");
        const core::Page& pg = doc.page(*found);
        const core::Layer* layer = nullptr;
        for (const core::Layer* la : preflight::art_layers(pg)) {
            const Json source = la->source && py_truthy(*la->source) ? *la->source : Json::object();
            if (core::py_equals(la->frame_id ? Json(*la->frame_id) : Json(), frame_id) && core::py_equals(py_get(source, "candidate"), candidate_id)) {
                layer = la;
                break;
            }
        }
        if (layer != nullptr) {
            if (const auto d = preflight::layer_dpi(pg, *layer, storage::AssetStore(path))) now = *d;
        }
        wanted = doc.spec.dpi.truthy() ? doc.spec.dpi.value() : 600.0;
        has_wanted = true;
        dpi = Json::object({{"dpi_before", now}, {"dpi_wanted", wanted}});
        if (upscale_on && py_truthy(now) && now.get<double>() < wanted * 0.95) {
            // (the enlargement is placed next: upscale keeps its pixels for the drawing)
            struct Adopting {
                bool& flag;
                explicit Adopting(bool& f) : flag(f) { flag = true; }
                ~Adopting() { flag = false; }
                Adopting(const Adopting&) = delete;
                Adopting& operator=(const Adopting&) = delete;
            };
            std::optional<Adopting> adopting(std::in_place, adopting_);
            const ToolResult bigger = invoke("upscale", Json::object({{"project", a["project"]}, {"page", page}, {"frame_id", frame_id},
                                                                       {"candidate_id", candidate_id}, {"scale", Json()}, {"method", a["method"]}}));
            adopting.reset();
            if (!bigger.ok) return stop("upscale", bigger);
            steps.push_back(Json::object({{"step", "upscale"}, {"ok", true}, {"candidate_id", bigger.data["candidate_id"]}, {"scale", py_get(bigger.data, "scale")}}));
            Json again_op = op;
            again_op["candidate_id"] = bigger.data["candidate_id"];
            const ToolResult again = ops(a["project"], Json::array({again_op}));
            if (!again.ok) return stop("adopt_upscaled", again);
            steps.push_back(Json::object({{"step", "adopt_upscaled"}, {"ok", true}, {"candidate_id", bigger.data["candidate_id"]}}));
            final_id = bigger.data["candidate_id"];
            dpi["dpi_after"] = py_get(bigger.data, "dpi_after");
        } else if (upscale_on) {
            steps.push_back(Json::object({{"step", "upscale"}, {"ok", true}, {"skipped", py_truthy(now) ? "解像度は足りている" : "解像度が分からない"}}));
        }
    }
    if (py_truthy(a["regions"])) {
        const ToolResult reported = invoke("report_regions", Json::object({{"project", a["project"]}, {"page", page}, {"frame_id", frame_id}, {"regions", a["regions"]}}));
        if (!reported.ok) return stop("report_regions", reported);
        steps.push_back(Json::object({{"step", "report_regions"}, {"ok", true}}));
    }
    const Json last = core::py_or(py_get(dpi, "dpi_after"), py_get(dpi, "dpi_before"));
    if (core::py_equals(to, Json("art")) && py_truthy(last) && has_wanted && wanted != 0.0 && core::to_float(last) < wanted * 0.95) {
        extra.push_back(warning("dpi_short", "/candidate_id",
                                "採用した絵は " + core::py_format_g(core::to_float(last)) + " dpi で、本の " + core::py_format_g(wanted) +
                                    " dpi に届いていない（印刷で粗く見えることがある）",
                                std::string("もっと大きい画像を作って取り込み直す（コマの縦横に合わせて描かせる）か、コマを小さくする") +
                                    (upscale_on ? "" : "。upscale: true で Genko が拡大する")));
    }
    Json data = Json::object({{"steps", steps}, {"page", page}, {"frame_id", frame_id}, {"candidate_id", candidate_id}, {"adopted", final_id},
                              {"upscaled", !core::py_equals(final_id, candidate_id)}});
    for (const auto& [key, value] : dpi.items()) data[key] = value;
    ToolResult out(true, std::move(data), joined(result.issues, extra));
    if (py_truthy(a["preview"])) {
        const ToolResult shown = invoke("render", Json::object({{"project", a["project"]}, {"page", page}, {"mode", core::py_equals(to, Json("draft")) ? "proof" : "print"},
                                                                 {"max_px", 512}, {"frame_id", frame_id}}));
        out.images = shown.images;
        out.files = shown.files;
        out.issues.insert(out.issues.end(), shown.issues.begin(), shown.issues.end());
    }
    return out;
}

std::variant<Json, ToolResult> StudioService::crop_inbox(const fs::path& path, const std::string& request_id, const Json& image, const Json& crop01) {
    std::vector<double> v;
    try {
        v = core::unpack_floats(crop01, 4);
    } catch (const core::Error&) {
        return fail("crop01 は [x, y, 幅, 高さ]（絵の中の 0..1）", "bad_crop", "/crop01");
    }
    const double x = v[0], y = v[1], w = v[2], h = v[3];
    if (!(0 <= x && x < 1 && 0 <= y && y < 1 && 0 < w && w <= 1 - x + 1e-6 && 0 < h && h <= 1 - y + 1e-6)) {
        return fail("crop01 は絵の中に収める（x, y は 0 以上、x+幅・y+高さは 1 まで）", "bad_crop", "/crop01");
    }
    std::string data;
    try {
        data = importer::read_source(path, image, 0);
    } catch (const importer::ImportError& exc) {
        return fail(exc.what(), "import_failed", exc.path());
    }
    const render::Image picture = open_picture(data);
    const auto r = [](double value) { return static_cast<int>(core::py_round_int(value)); };
    const render::Image cut = picture.crop(render::Box{r(x * picture.width()), r(y * picture.height()), r((x + w) * picture.width()), r((y + h) * picture.height())});
    const fs::path folder = importer::inbox(path) / core::path_from_utf8(request_id);
    fs::create_directories(folder);
    const std::string stem = stem_of(py_str(core::py_or(py_get(image, "file"), Json("asset"))));
    const fs::path target = folder / core::path_from_utf8(stem + "_crop.png");
    util::write_file(target, picture_png(cut));
    Json out = Json::object();
    for (const auto& [key, value] : image.items()) {
        if (key != "asset") out[key] = value;
    }
    out["file"] = core::path_to_utf8(target.lexically_relative(path));
    return out;
}

namespace {

// Detect and trim thin premature blank outer rims (1 px up to 4.5% of canvas width/height) where drawn strokes
// (doors, desks, windows, hair) run up toward the border and abruptly terminate in a thin white gap short of the edge,
// while leaving wide intentional negative space untouched.
std::optional<std::pair<Json, Json>> trim_premature_edge_gaps_inbox(const fs::path& path, const std::string& request_id,
                                                                    const Json& image) {
    std::string raw;
    try {
        raw = importer::read_source(path, image, 0);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    const render::Image src = open_picture(raw);
    const int w = src.width(), h = src.height();
    if (w < 64 || h < 64) return std::nullopt;

    const render::Image gray = src.convert("L");
    const std::string gbytes = gray.tobytes();
    const auto g_at = [&](int x, int y) -> int {
        return static_cast<unsigned char>(gbytes[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)]);
    };

    const int max_x = std::max(2, static_cast<int>(std::lround(w * 0.045)));
    const int max_y = std::max(2, static_cast<int>(std::lround(h * 0.045)));
    const int probe_x = std::max(4, static_cast<int>(std::lround(w * 0.018)));
    const int probe_y = std::max(4, static_cast<int>(std::lround(h * 0.018)));

    const auto col_is_blank = [&](int x) {
        int light = 0;
        for (int y = 0; y < h; ++y) {
            const int v = g_at(x, y);
            if (v < 205) return false;
            if (v >= 230) ++light;
        }
        return light >= h * 97 / 100;
    };
    const auto row_is_blank = [&](int y) {
        int light = 0;
        for (int x = 0; x < w; ++x) {
            const int v = g_at(x, y);
            if (v < 205) return false;
            if (v >= 230) ++light;
        }
        return light >= w * 97 / 100;
    };

    int gap_l = 0;
    while (gap_l <= max_x && gap_l < w / 4 && col_is_blank(gap_l)) ++gap_l;
    int gap_r = 0;
    while (gap_r <= max_x && gap_r < w / 4 && col_is_blank(w - 1 - gap_r)) ++gap_r;
    int gap_t = 0;
    while (gap_t <= max_y && gap_t < h / 4 && row_is_blank(gap_t)) ++gap_t;
    int gap_b = 0;
    while (gap_b <= max_y && gap_b < h / 4 && row_is_blank(h - 1 - gap_b)) ++gap_b;

    const auto has_terminated_ink_x = [&](int x0, int x1) {
        x0 = std::clamp(x0, 0, w);
        x1 = std::clamp(x1, x0, w);
        int dark = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = x0; x < x1; ++x) {
                if (g_at(x, y) < 200) ++dark;
            }
        }
        return dark >= std::max(6, h / 60);
    };
    const auto has_terminated_ink_y = [&](int y0, int y1) {
        y0 = std::clamp(y0, 0, h);
        y1 = std::clamp(y1, y0, h);
        int dark = 0;
        for (int y = y0; y < y1; ++y) {
            for (int x = 0; x < w; ++x) {
                if (g_at(x, y) < 200) ++dark;
            }
        }
        return dark >= std::max(6, w / 60);
    };

    const int cut_l = (gap_l >= 1 && gap_l <= max_x && has_terminated_ink_x(gap_l, gap_l + probe_x)) ? std::min(w / 12, gap_l + 1) : 0;
    const int cut_r = (gap_r >= 1 && gap_r <= max_x && has_terminated_ink_x(w - gap_r - probe_x, w - gap_r)) ? std::min(w / 12, gap_r + 1) : 0;
    const int cut_t = (gap_t >= 1 && gap_t <= max_y && has_terminated_ink_y(gap_t, gap_t + probe_y)) ? std::min(h / 12, gap_t + 1) : 0;
    const int cut_b = (gap_b >= 1 && gap_b <= max_y && has_terminated_ink_y(h - gap_b - probe_y, h - gap_b)) ? std::min(h / 12, gap_b + 1) : 0;

    if (cut_l + cut_r + cut_t + cut_b == 0 || (w - cut_l - cut_r) < 32 || (h - cut_t - cut_b) < 32) return std::nullopt;

    const render::Image trimmed_img = src.crop(render::Box{cut_l, cut_t, w - cut_r, h - cut_b});
    const fs::path folder = importer::inbox(path) / core::path_from_utf8(request_id);
    fs::create_directories(folder);
    const std::string stem = stem_of(py_str(core::py_or(py_get(image, "file"), Json("asset"))));
    const fs::path out_file = folder / core::path_from_utf8(stem + "_edgetrim.png");
    util::write_file(out_file, picture_png(trimmed_img));

    Json out_img = Json::object();
    for (const auto& [key, value] : image.items()) {
        if (key != "asset") out_img[key] = value;
    }
    out_img["file"] = core::path_to_utf8(out_file.lexically_relative(path));
    Json step = Json::object({{"step", "edge_trim"},
                              {"ok", true},
                              {"file", out_img["file"]},
                              {"trimmed_px", Json::array({cut_l, cut_t, cut_r, cut_b})}});
    return std::pair<Json, Json>{std::move(out_img), std::move(step)};
}

// P0-B1: Fit a bleed panel's artwork across 100% of the visible trim_rect_mm interior (`kTrimDriftMm = 0.0` so no
// artificial white band ever appears inside the trimmed page!) while mirror-extruding the outer print-bleed bands
// (`bleed_rect_mm` + `pad_mm`) seamlessly from `safe_img`'s border pixels so foreground props/heads near the edges are
// never sliced off at trim AND desk/window lines continue naturally across the print bleed.
std::optional<std::pair<Json, Json>> trim_safe_bleed_inbox(const fs::path& path, const core::Document& doc, const core::Page& pg,
                                                           const core::Frame& frame, const std::string& request_id, const Json& image,
                                                           double pad_mm, bool explicit_trim_safe) {
    if (!frame.bleed) return std::nullopt;
    const core::OuterEdges edges = core::outer_edges(pg, frame);
    if (!edges.left && !edges.top && !edges.right && !edges.bottom) return std::nullopt;
    const core::Rect target = core::default_target(pg, frame, "bleed", pad_mm);
    const core::Rect trim = pg.trim_rect_mm();
    const double tw = target.width.value(), th = target.height.value();
    if (!(tw > 10.0 && th > 10.0)) return std::nullopt;

    // Map safe_img edge-to-edge across 100% of trim_rect_mm (0.0 mm inward drift so trimmed pages never show an inner margin!).
    constexpr double kTrimDriftMm = 0.0;
    const double cut_l = edges.left ? std::max(0.0, (trim.x.value() + kTrimDriftMm) - target.x.value()) : 0.0;
    const double cut_t = edges.top ? std::max(0.0, (trim.y.value() + kTrimDriftMm) - target.y.value()) : 0.0;
    const double cut_r = edges.right ? std::max(0.0, (target.x.value() + tw) - (trim.x.value() + trim.width.value() - kTrimDriftMm)) : 0.0;
    const double cut_b = edges.bottom ? std::max(0.0, (target.y.value() + th) - (trim.y.value() + trim.height.value() - kTrimDriftMm)) : 0.0;
    if (cut_l + cut_t + cut_r + cut_b < 0.5) return std::nullopt;
    const double safe_w = tw - cut_l - cut_r;
    const double safe_h = th - cut_t - cut_b;
    if (!(safe_w > 8.0 && safe_h > 8.0)) return std::nullopt;

    std::string raw;
    try {
        raw = importer::read_source(path, image, 0);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    const render::Image src = open_picture(raw);
    if (src.width() < 16 || src.height() < 16) return std::nullopt;
    const render::Image gray = src.convert("L");
    const std::string gbytes = gray.tobytes();
    const int gw = gray.width(), gh = gray.height();
    const auto g_at = [&](int x, int y) -> int {
        return static_cast<unsigned char>(gbytes[static_cast<std::size_t>(y) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(x)]);
    };

    // Measure foreground dark ink (< 205) near each outer bleed band and paper brightness along the outer border.
    std::vector<int> border_vals;
    border_vals.reserve(static_cast<std::size_t>(2 * (gw + gh)));
    for (int x = 0; x < gw; ++x) {
        border_vals.push_back(g_at(x, 0));
        border_vals.push_back(g_at(x, gh - 1));
    }
    for (int y = 0; y < gh; ++y) {
        border_vals.push_back(g_at(0, y));
        border_vals.push_back(g_at(gw - 1, y));
    }
    std::sort(border_vals.begin(), border_vals.end());
    const int border_p75 = border_vals[border_vals.size() * 3 / 4];

    const auto band_has_ink = [&](int x0, int y0, int x1, int y1) {
        x0 = std::clamp(x0, 0, gw);
        x1 = std::clamp(x1, x0, gw);
        y0 = std::clamp(y0, 0, gh);
        y1 = std::clamp(y1, y0, gh);
        const int area = (x1 - x0) * (y1 - y0);
        if (area <= 0) return false;
        int dark = 0;
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                if (g_at(x, y) < 205) ++dark;
            }
        }
        return dark >= std::max(8, area / 80);  // >= 1.25% dark strokes in the trim-cut band
    };
    const int band_l = static_cast<int>(std::ceil(gw * (cut_l / tw)));
    const int band_t = static_cast<int>(std::ceil(gh * (cut_t / th)));
    const int band_r = static_cast<int>(std::ceil(gw * (cut_r / tw)));
    const int band_b = static_cast<int>(std::ceil(gh * (cut_b / th)));
    const bool ink_l = cut_l > 0.5 && band_has_ink(0, 0, band_l, gh);
    const bool ink_t = cut_t > 0.5 && band_has_ink(0, 0, gw, band_t);
    const bool ink_r = cut_r > 0.5 && band_has_ink(gw - band_r, 0, gw, gh);
    const bool ink_b = cut_b > 0.5 && band_has_ink(0, gh - band_b, gw, gh);

    if (!explicit_trim_safe) {
        // Under automatic crop01: "auto", only intervene when light-paper manga art has dark ink entering the bleed-cut zone.
        if (border_p75 < 230 || !(ink_l || ink_t || ink_r || ink_b)) return std::nullopt;
    }

    // 1. Crop src to safe_aspect (safe_w / safe_h), biasing away from cutting sides that contain outer foreground ink.
    render::Image safe_img = src.convert(doc.spec.expression == "color" ? "RGB" : "L");
    const double safe_aspect = safe_w / safe_h;
    const double img_aspect = static_cast<double>(safe_img.width()) / static_cast<double>(safe_img.height());
    if (std::abs(std::log(img_aspect / safe_aspect)) > 0.0198) {
        if (img_aspect > safe_aspect) {
            const int keep_w = std::max(8, static_cast<int>(std::lround(safe_img.height() * safe_aspect)));
            const int slack = safe_img.width() - keep_w;
            const int x0 = (ink_l && !ink_r) ? 0 : (ink_r && !ink_l) ? slack : slack / 2;
            safe_img = safe_img.crop(render::Box{x0, 0, x0 + keep_w, safe_img.height()});
        } else {
            const int keep_h = std::max(8, static_cast<int>(std::lround(safe_img.width() / safe_aspect)));
            const int slack = safe_img.height() - keep_h;
            const int y0 = (ink_t && !ink_b) ? 0 : (ink_b && !ink_t) ? slack : slack / 2;
            safe_img = safe_img.crop(render::Box{0, y0, safe_img.width(), y0 + keep_h});
        }
    }

    // 2. Mirror-extrude safe_img outward into the print-bleed bands (outside trim_rect_mm) so lines and paper tones
    //    continue seamlessly across the print bleed with zero flat-color seams.
    const int sw = safe_img.width(), sh = safe_img.height();
    const int out_w = std::max(sw, static_cast<int>(std::lround(sw * tw / safe_w)));
    const int out_h = std::max(sh, static_cast<int>(std::lround(sh * th / safe_h)));
    const int pad_l = std::clamp(static_cast<int>(std::lround(out_w * (cut_l / tw))), 0, out_w - sw);
    const int pad_t = std::clamp(static_cast<int>(std::lround(out_h * (cut_t / th))), 0, out_h - sh);

    const std::size_t ch = safe_img.mode() == "L" ? 1 : 3;
    const std::string src_bytes = safe_img.tobytes();
    std::string dst_bytes(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * ch, '\xff');
    const auto reflect_idx = [](int coord, int pad, int span) -> int {
        if (span <= 1) return 0;
        int rel = coord - pad;
        if (rel < 0) rel = -1 - rel;
        else if (rel >= span) rel = 2 * span - 1 - rel;
        return std::clamp(rel, 0, span - 1);
    };
    for (int y = 0; y < out_h; ++y) {
        const int sy = reflect_idx(y, pad_t, sh);
        const std::size_t src_row = static_cast<std::size_t>(sy) * static_cast<std::size_t>(sw) * ch;
        const std::size_t dst_row = static_cast<std::size_t>(y) * static_cast<std::size_t>(out_w) * ch;
        if (ch == 1 && pad_l == 0 && out_w == sw) {
            std::copy_n(src_bytes.data() + src_row, static_cast<std::size_t>(sw), dst_bytes.data() + dst_row);
            continue;
        }
        for (int x = 0; x < out_w; ++x) {
            const int sx = reflect_idx(x, pad_l, sw);
            for (std::size_t c = 0; c < ch; ++c) {
                dst_bytes[dst_row + static_cast<std::size_t>(x) * ch + c] = src_bytes[src_row + static_cast<std::size_t>(sx) * ch + c];
            }
        }
    }
    const render::Image canvas = render::Image::frombytes(safe_img.mode(), render::Size{out_w, out_h}, dst_bytes);

    const fs::path folder = importer::inbox(path) / core::path_from_utf8(request_id);
    fs::create_directories(folder);
    const std::string stem = stem_of(py_str(core::py_or(py_get(image, "file"), Json("asset"))));
    const fs::path out_file = folder / core::path_from_utf8(stem + "_trimsafe.png");
    util::write_file(out_file, picture_png(canvas));

    Json out_img = Json::object();
    for (const auto& [key, value] : image.items()) {
        if (key != "asset") out_img[key] = value;
    }
    out_img["file"] = core::path_to_utf8(out_file.lexically_relative(path));
    Json step = Json::object({{"step", "trim_safe"},
                              {"ok", true},
                              {"file", out_img["file"]},
                              {"bleed_cut_mm", Json::array({core::py_round(cut_l, 2), core::py_round(cut_t, 2), core::py_round(cut_r, 2), core::py_round(cut_b, 2)})}});
    return std::pair<Json, Json>{std::move(out_img), std::move(step)};
}

}  // namespace

ToolResult StudioService::take_panel_art(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const Json& request_id = a["request_id"];
    const auto request = studio::read_request(path, py_str(request_id));
    if (!request) return fail("依頼 " + py_str(request_id) + " はない（generation_request で作る）", "no_request", "/request_id");
    const Json target = util::or_dict(py_get(*request, "target"));
    if (!core::is_one_of(py_get(*request, "purpose"), {"panel_art", "draft"}) || !core::truthy_at(target, "frame_id")) {
        return fail("take_panel_art はコマの依頼（panel_art・draft）だけ。設定画・場所は import_images と承認で", "not_a_panel", "/request_id");
    }
    const Json page(core::to_int(util::item(target, "page")));
    const Json frame_id(py_str(target["frame_id"]));
    const Json to = core::py_equals(py_get(*request, "purpose"), Json("draft")) ? Json("draft") : Json("art");
    if (core::py_equals(to, Json("draft"))) {  // (refused before anything is imported: the book stays as it was)
        const core::Document doc = load_episode(path);
        const auto at = page_at(doc, page);
        if (at && !core::allow_draft_art(doc) && before_the_name(actor_, doc, doc.page(*at))) {
            return fail(py_str(page) + " ページのネームが承認されていない（承認の前のネーム・下描きに画像は置かない。" + std::string(kRoughIsLines) + "）",
                        "name_not_approved", "/request_id");
        }
    }
    Json steps = Json::array();
    const auto stop = [&steps](const char* step, const ToolResult& result) {
        steps.push_back(Json::object({{"step", step}, {"ok", false}}));
        Json data = Json::object({{"steps", steps}, {"stopped_at", step}});
        for (const auto& [key, value] : result.data.items()) data[key] = value;
        return ToolResult(false, std::move(data), result.issues, result.images, result.files);
    };
    Json image = a["image"];
    Json resolved_crop = a["crop01"];
    const Json trim_safe_arg = py_get(a, "trim_safe");
    const bool explicit_trim_safe = py_truthy(trim_safe_arg) || core::py_equals(resolved_crop, Json("trim_safe"));
    const bool allow_auto_trim_safe =
        explicit_trim_safe || (core::py_equals(resolved_crop, Json("auto")) && !(trim_safe_arg.is_boolean() && !trim_safe_arg.get<bool>()));
    if (core::py_equals(resolved_crop, Json("auto")) || explicit_trim_safe) {
        if (auto edge_trimmed = trim_premature_edge_gaps_inbox(path, py_str(request_id), image)) {
            image = std::move(edge_trimmed->first);
            steps.push_back(std::move(edge_trimmed->second));
        }
    }
    if (allow_auto_trim_safe) {
        const core::Document doc = load_episode(path);
        if (const auto at = page_at(doc, page)) {
            const core::Page& pg = doc.page(*at);
            const core::Frame* target_frame = nullptr;
            for (const core::Frame* lf : pg.leaf_frames()) {
                if (lf->id == py_str(frame_id)) {
                    target_frame = lf;
                    break;
                }
            }
            if (target_frame != nullptr && target_frame->bleed) {
                const Json sz = util::or_dict(py_get(*request, "size"));
                const double pad = core::to_float(core::py_or(py_get(sz, "pad_mm"), Json(2.0)));
                if (auto padded = trim_safe_bleed_inbox(path, doc, pg, *target_frame, py_str(request_id), image, pad, explicit_trim_safe)) {
                    image = std::move(padded->first);
                    steps.push_back(std::move(padded->second));
                    resolved_crop = Json();
                } else if (core::py_equals(resolved_crop, Json("trim_safe"))) {
                    resolved_crop = Json("auto");
                }
            } else if (core::py_equals(resolved_crop, Json("trim_safe"))) {
                resolved_crop = Json("auto");
            }
        }
    }
    if (core::py_equals(resolved_crop, Json("auto"))) {
        resolved_crop = Json();
        std::string raw_pic;
        try {
            raw_pic = importer::read_source(path, image, 0);
            const render::Size ps = render::picture_size(raw_pic);
            const Json sz = util::or_dict(py_get(*request, "size"));
            double target_aspect = 0.0;
            if (core::truthy_at(sz, "frame_mm")) {
                const auto wh = core::unpack_values(sz["frame_mm"], 2);
                const double pad = core::to_float(core::py_or(py_get(sz, "pad_mm"), Json(0)));
                target_aspect = (core::to_float(wh[0]) + 2 * pad) / std::max(1e-6, core::to_float(wh[1]) + 2 * pad);
            } else if (core::truthy_at(sz, "suggested_px")) {
                const auto wh = core::unpack_values(sz["suggested_px"], 2);
                target_aspect = core::to_float(wh[0]) / std::max(1e-6, core::to_float(wh[1]));
            }
            if (ps.width > 0 && ps.height > 0 && target_aspect > 0.0) {
                const double img_aspect = static_cast<double>(ps.width) / static_cast<double>(ps.height);
                if (std::abs(std::log(img_aspect / target_aspect)) > 0.0198) {
                    if (img_aspect > target_aspect) {
                        const double w = target_aspect / img_aspect;
                        resolved_crop = Json::array({core::py_round((1.0 - w) / 2.0, 4), 0.0, core::py_round(w, 4), 1.0});
                    } else {
                        const double h = img_aspect / target_aspect;
                        resolved_crop = Json::array({0.0, core::py_round((1.0 - h) / 2.0, 4), 1.0, core::py_round(h, 4)});
                    }
                }
            }
        } catch (const importer::ImportError& exc) {
            return stop("crop", fail(exc.what(), "import_failed", exc.path()));
        } catch (const std::exception&) {
        }
        if (resolved_crop.is_null() && core::truthy_at(util::or_dict(py_get(*request, "size")), "suggested_crop01")) {
            resolved_crop = (*request)["size"]["suggested_crop01"];
        }
    }
    if (py_truthy(resolved_crop)) {
        auto cut = crop_inbox(path, py_str(request_id), image, resolved_crop);
        if (auto* failed = std::get_if<ToolResult>(&cut)) return stop("crop", *failed);
        image = std::get<Json>(cut);
        steps.push_back(Json::object({{"step", "crop"}, {"ok", true}, {"file", image["file"]}, {"crop01", resolved_crop}}));
    }
    const ToolResult imported = invoke("import_images", Json::object({{"project", a["project"]}, {"request_id", request_id}, {"images", Json::array({image})},
                                                                      {"preview", false}}));
    if (!imported.ok) return stop("import", imported);
    const Json candidate = imported.data["candidates"][0];
    steps.push_back(Json::object({{"step", "import"}, {"ok", true}, {"candidate_id", candidate}}));
    Json adopt_args = Json::object({{"project", a["project"]},
                                    {"candidate_id", candidate},
                                    {"page", page},
                                    {"frame_id", frame_id},
                                    {"to", to},
                                    {"regions", a["regions"]},
                                    {"upscale", a["upscale"]},
                                    {"method", a["method"]}});
    for (const char* key : {"above_frames", "clip_to"}) {
        if (a.contains(key) && !a[key].is_null()) adopt_args[key] = a[key];
    }
    const ToolResult adopted = invoke("adopt", adopt_args);
    if (!adopted.ok) {
        const Json theirs = core::py_or(py_get(adopted.data, "steps"), Json::array({Json::object({{"step", "adopt"}, {"ok", false}})}));
        for (const Json& s : core::iterate(theirs)) steps.push_back(s);
        Json data = adopted.data;
        data["steps"] = steps;
        data["stopped_at"] = py_get(adopted.data, "stopped_at", Json("adopt"));
        return ToolResult(false, std::move(data), adopted.issues);
    }
    for (const Json& s : core::iterate(adopted.data["steps"])) steps.push_back(s);
    Json data = Json::object({{"steps", steps}});
    for (const auto& [key, value] : adopted.data.items()) {
        if (key != "steps") data[key] = value;
    }
    data["note"] = "候補の点検（review_candidates）と人の承認は別。作画の承認の後に採用し直すと、承認は取り直しになる";
    return ToolResult(true, std::move(data), joined(imported.issues, adopted.issues), adopted.images, adopted.files);
}

ToolResult StudioService::take_page_art(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const auto at = page_at(doc, a["page"]);
    if (!at) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
    const std::vector<Json> panels = core::iterate(a["panels"]);
    Json results = Json::array();
    std::vector<Issue> all_issues;
    std::vector<std::string> last_images;
    std::vector<std::string> last_files;
    std::int64_t adopted_count = 0;
    for (std::size_t i = 0; i < panels.size(); ++i) {
        const Json& entry = panels[i];
        const std::string where = "/panels/" + std::to_string(i);
        if (!entry.is_object() || !core::truthy_at(entry, "request_id") || !core::truthy_at(entry, "image")) {
            return fail("コマごとの項目には依頼番号と画像が必要です", "bad_panel_entry", where);
        }
        Json sub = Json::object({{"project", a["project"]},
                                 {"request_id", entry["request_id"]},
                                 {"image", entry["image"]},
                                 {"regions", py_get(entry, "regions")},
                                 {"upscale", entry.contains("upscale") ? entry["upscale"] : a["upscale"]},
                                 {"method", entry.contains("method") && py_truthy(entry["method"]) ? entry["method"] : a["method"]},
                                 {"crop01", py_get(entry, "crop01")}});
        for (const char* key : {"above_frames", "clip_to", "trim_safe"}) {
            if (entry.contains(key) && !entry[key].is_null()) sub[key] = entry[key];
        }
        if (!sub.contains("trim_safe") && a.contains("trim_safe") && !a["trim_safe"].is_null()) sub["trim_safe"] = a["trim_safe"];
        ToolResult one = invoke("take_panel_art", sub);
        all_issues.insert(all_issues.end(), one.issues.begin(), one.issues.end());
        if (!one.ok) {
            return ToolResult(false,
                              Json::object({{"page", a["page"]},
                                            {"adopted_count", adopted_count},
                                            {"results", std::move(results)},
                                            {"stopped_at_index", static_cast<std::int64_t>(i)},
                                            {"stopped_request_id", entry["request_id"]},
                                            {"stopped_at", py_get(one.data, "stopped_at", Json("panel"))}}),
                              std::move(all_issues), std::move(one.images), std::move(one.files));
        }
        ++adopted_count;
        results.push_back(Json::object({{"request_id", entry["request_id"]},
                                        {"frame_id", py_get(one.data, "frame_id")},
                                        {"candidate_id", py_get(one.data, "candidate_id")},
                                        {"adopted", py_get(one.data, "adopted")},
                                        {"upscaled", py_get(one.data, "upscaled", Json(false))},
                                        {"steps", py_get(one.data, "steps")}}));
        if (!one.images.empty()) last_images = std::move(one.images);
        if (!one.files.empty()) last_files = std::move(one.files);
    }
    Json data = Json::object({{"page", a["page"]}, {"adopted_count", adopted_count}, {"results", std::move(results)}, {"finished", false}});
    if (a.contains("finish") && py_truthy(a["finish"])) {
        ToolResult fin = invoke("finish_page",
                                Json::object({{"project", a["project"]},
                                              {"page", a["page"]},
                                              {"commit", true},
                                              {"move_misread", a.contains("move_misread") && py_truthy(a["move_misread"])},
                                              {"skip_art_fx", a.contains("skip_art_fx") && py_truthy(a["skip_art_fx"])}}));
        all_issues.insert(all_issues.end(), fin.issues.begin(), fin.issues.end());
        if (!fin.ok) {
            data["stopped_at"] = "finish_page";
            return ToolResult(false, std::move(data), std::move(all_issues), std::move(fin.images), std::move(fin.files));
        }
        data["finished"] = true;
        data["finish_changes"] = py_get(fin.data, "changes");
        if (!fin.images.empty()) last_images = std::move(fin.images);
        if (!fin.files.empty()) last_files = std::move(fin.files);
    }
    return ToolResult(true, std::move(data), std::move(all_issues), std::move(last_images), std::move(last_files));
}

ToolResult StudioService::report_regions(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const auto at = page_at(doc, a["page"]);
    if (!at) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
    const core::Page& target = doc.page(*at);
    const core::Layer* layer = nullptr;
    for (const core::Layer& lay : target.layers) {
        const Json source = lay.source && py_truthy(*lay.source) ? *lay.source : Json::object();
        if (lay.kind == core::LayerKind::Placed && core::py_equals(lay.frame_id ? Json(*lay.frame_id) : Json(), a["frame_id"]) &&
            core::py_equals(py_get(source, "to", Json("art")), Json("art"))) {
            layer = &lay;
            break;
        }
    }
    Json converted = Json::array();
    Json regions_input = a["regions"];
    if (core::py_equals(regions_input, Json("auto"))) {
        regions_input = Json::array();
        try {
            const Json wanted_frame(py_str(a["frame_id"]));
            const core::Frame& frame = briefs::find_frame(target, wanted_frame);
            const Json panel = frame.panel && py_truthy(*frame.panel) ? *frame.panel : Json::object();
            const Json adopted_id = py_get(util::or_dict(py_get(panel, "adopted")), "art");
            const std::vector<Json> cands = core::iterate(py_get(panel, "candidates", Json::array()));
            const auto find_cand = [&cands](const Json& cid) -> const Json* {
                for (const Json& c : cands) {
                    if (core::py_equals(py_get(c, "id"), cid)) return &c;
                }
                return nullptr;
            };
            const Json* cur = find_cand(adopted_id);
            for (int hop = 0; cur != nullptr && hop < 4; ++hop) {
                const Json sr = py_get(util::or_dict(py_get(*cur, "metrics")), "suggested_regions");
                if (sr.is_array() && !sr.empty()) {
                    regions_input = sr;
                    break;
                }
                cur = py_truthy(py_get(*cur, "parent")) ? find_cand(py_get(*cur, "parent")) : nullptr;
            }
            if (regions_input.empty()) {
                const std::array<core::Num, 4> rect{frame.rect.x, frame.rect.y, frame.rect.width, frame.rect.height};
                for (const Figure& f : service::figures(panel, rect)) {
                    regions_input.push_back(Json::object({{"kind", "person"}, {"char", f.char_id}, {"rect_mm", box_json(f.body, 2)}, {"confidence", 0.5}}));
                    regions_input.push_back(Json::object({{"kind", "face"}, {"char", f.char_id}, {"rect_mm", box_json(f.head, 2)}, {"confidence", 0.5}}));
                }
            }
        } catch (const std::exception&) {
        }
    }
    const std::vector<Json> regions = core::iterate(core::py_or(regions_input, Json::array()));
    for (std::size_t i = 0; i < regions.size(); ++i) {
        const Json& region = regions[i];
        const std::string where = "/regions/" + std::to_string(i);
        if (!region.is_object() || !core::truthy_at(region, "kind")) return fail("region は {kind, rect_mm | box01, char?}", "bad_region", where);
        Json item = Json::object();
        for (const char* key : {"kind", "char", "confidence"}) {
            if (!py_get(region, key).is_null()) item[key] = region[key];
        }
        if (core::truthy_at(region, "rect_mm")) {
            Json rect = Json::array();
            for (const Json& v : core::iterate(region["rect_mm"])) rect.push_back(core::py_round(core::to_float(v), 2));
            item["rect_mm"] = std::move(rect);
        } else if (core::truthy_at(region, "box01")) {
            if (layer == nullptr || !layer->placement_mm) return fail("box01 は採用した絵に対する座標。先に adopt する", "no_art", where);
            std::vector<double> b;
            for (const Json& v : core::iterate(region["box01"])) b.push_back(core::to_float(v));
            if (b.size() < 4) core::raise_index_error();
            const core::Rect& pl = *layer->placement_mm;
            item["rect_mm"] = Json::array({core::py_round(pl.x.value() + b[0] * pl.width.value(), 2), core::py_round(pl.y.value() + b[1] * pl.height.value(), 2),
                                           core::py_round(b[2] * pl.width.value(), 2), core::py_round(b[3] * pl.height.value(), 2)});
        } else {
            return fail("rect_mm か box01 が要る", "bad_region", where);
        }
        converted.push_back(std::move(item));
    }
    ToolResult result = ops(a["project"], Json::array({Json::object({{"op", "replace_regions"}, {"page", a["page"]}, {"frame_id", a["frame_id"]},
                                                                     {"source", "agent"}, {"regions", converted}})}));
    if (result.ok) {
        const core::Document after = load_episode(path);
        const auto found = page_at(after, a["page"]);  // (gone since the regions were saved: Python's StopIteration)
        if (!found) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
        const auto [plan_ops, notes] = finish::plan(after, after.page(*found));
        (void)plan_ops;
        Json preview_notes = Json::array();
        for (const Json& n : notes) {
            if (core::py_equals(py_get(n, "frame_id"), a["frame_id"])) preview_notes.push_back(n);
        }
        result.data["finish_preview"] = std::move(preview_notes);
    }
    return result;
}

ToolResult StudioService::finish_page(const Json& a) {
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const auto at = page_at(doc, a["page"]);
    if (!at) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
    if (!doc.page(*at).art_ok && !core::review_at_end(doc)) {
        return fail(py_str(a["page"]) + " ページの作画が承認されていない", "art_not_approved", "/page");
    }
    finish::Options finish_opts;
    finish_opts.move_misread = a.contains("move_misread") && py_truthy(a["move_misread"]);
    finish_opts.skip_art_fx = a.contains("skip_art_fx") && py_truthy(a["skip_art_fx"]);
    auto [plan_ops, notes] = finish::plan(doc, doc.page(*at), finish_opts);
    Work work{doc, Json::array()};
    try {
        work.apply(plan_ops, actor_);
    } catch (const core::ApplyError& exc) {
        return fail(exc.what(), "apply_failed", "/");
    }
    const std::string bytes = preview(work.doc, a["page"], "proof", Json(1024), Json());
    Json data = Json::object({{"committed", false}, {"page", a["page"]}, {"changes", notes}, {"ops", static_cast<std::int64_t>(plan_ops.size())}});
    if (py_truthy(a["commit"])) {
        Session session(path, actor_);
        const auto found = page_at(session.doc(), a["page"]);  // (gone since it was read: Python's StopIteration)
        if (!found) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
        const auto again = finish::plan(session.doc(), session.doc().page(*found), finish_opts);
        session.apply(again.first, actor_);
        session.save(actor_);
        data["committed"] = true;
        data["changes"] = again.second;
    }
    return ToolResult(true, std::move(data), {}, {bytes});
}

ToolResult StudioService::derive(const Json& a) {
    const Json& kind = a["kind"];
    if (!core::is_one_of(kind, {"lineart", "cutout"})) return fail("kind は lineart / cutout のどれか", "bad_kind", "/kind");
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const auto at = page_at(doc, a["page"]);
    if (!at) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
    const core::Frame* target_frame = nullptr;
    Json panel;
    try {
        const Json wanted_frame(py_str(a["frame_id"]));
        const core::Frame& frame = briefs::find_frame(doc.page(*at), wanted_frame);
        target_frame = &frame;
        panel = frame.panel && py_truthy(*frame.panel) ? *frame.panel : Json::object();
    } catch (const core::PyUncaught& e) {
        if (e.type() != "KeyError" && e.type() != "IndexError") throw;
        return fail("コマ " + py_str(a["frame_id"]) + " はない", "no_frame", "/frame_id");
    }
    const Json source_id = py_truthy(a["candidate_id"]) ? a["candidate_id"] : py_get(util::or_dict(py_get(panel, "adopted")), "art");
    Json source;
    for (const Json& c : core::iterate(py_get(panel, "candidates", Json::array()))) {
        if (core::py_equals(py_get(c, "id"), source_id)) {
            source = c;
            break;
        }
    }
    if (source.is_null()) return fail("元の候補が無い（candidate_id を渡すか、先に採用する）", "no_candidate", "/candidate_id");
    storage::AssetStore store(path);
    const auto data = store.get_bytes(py_str(util::item(source, "asset")), ".png");
    if (!data) return fail("候補 " + py_str(source_id) + " の画像が assets/ に無い", "asset_missing", "/candidate_id");
    const Json params = util::or_dict(a["params"]);

    if (core::py_equals(kind, Json("cutout"))) {
        const render::Image src_rgba = open_picture(*data).convert("RGBA");
        const int w = src_rgba.width();
        const int h = src_rgba.height();
        const std::size_t sw = static_cast<std::size_t>(w);
        const std::size_t sh = static_cast<std::size_t>(h);
        const render::Image white = render::Image::create("RGBA", src_rgba.size(), render::Ink{255, 255, 255, 255});
        const render::Image over_white = render::alpha_composite(white, src_rgba).convert("RGB");
        const std::string rgb_raw = over_white.tobytes();
        render::segment::RgbImage guide_rgb(sw, sh);
        for (std::size_t i = 0; i < sw * sh; ++i) {
            guide_rgb.px[i] = {static_cast<float>(static_cast<unsigned char>(rgb_raw[i * 3])) / 255.0f,
                               static_cast<float>(static_cast<unsigned char>(rgb_raw[i * 3 + 1])) / 255.0f,
                               static_cast<float>(static_cast<unsigned char>(rgb_raw[i * 3 + 2])) / 255.0f};
        }
        const render::segment::ImageSampler sampler(guide_rgb);
        const render::segment::Rect canvas{0, 0, w, h};
        std::optional<render::segment::Region> region;
        if (core::truthy_at(params, "box01")) {
            try {
                const std::vector<double> b = core::unpack_floats(params["box01"], 4);
                const render::segment::Rect seed{std::clamp(static_cast<int>(std::floor(b[0] * w)), 0, w),
                                                 std::clamp(static_cast<int>(std::floor(b[1] * h)), 0, h),
                                                 std::clamp(static_cast<int>(std::ceil((b[0] + b[2]) * w)), 0, w),
                                                 std::clamp(static_cast<int>(std::ceil((b[1] + b[3]) * h)), 0, h)};
                if (seed.width() >= 8 && seed.height() >= 8) {
                    region = render::segment::object_select(sampler, canvas, seed, 110'000);
                }
            } catch (const std::exception&) {
            }
        }
        if (!region || region->box.empty()) {
            region = render::segment::select_subject(sampler, canvas);
            if (region && !region->box.empty()) {
                const render::Image rimg = render::selection_ext::region_image(*region, src_rgba.size());
                std::size_t lit = 0;
                for (unsigned char b : rimg.tobytes()) {
                    if (b >= 128) ++lit;
                }
                // If whole-canvas saliency grabbed the white paper margin (>88% of all pixels), re-seed from the subject interior.
                if (lit * 100 > sw * sh * 88) region.reset();
            }
        }
        if (!region || region->box.empty()) {
            const render::segment::Rect center{w / 5, h / 10, std::max(w / 5 + 1, w - w / 5), std::max(h / 10 + 1, h - 2)};
            if (center.width() >= 8 && center.height() >= 8) region = render::segment::object_select(sampler, canvas, center, 64'000);
        }
        std::vector<float> matte(sw * sh, 0.0f);
        if (region && !region->box.empty()) {
            matte = render::selection_ext::from_l(render::selection_ext::region_image(*region, src_rgba.size()));
            render::matting::RefineParams rp;
            rp.radius = static_cast<float>(core::to_float(core::py_or(py_get(params, "radius"), Json(3.0))));
            rp.smart_radius = true;
            rp.feather = static_cast<float>(core::to_float(core::py_or(py_get(params, "feather"), Json(0.8))));
            rp.contrast = 20.0f;
            matte = render::matting::refine_buffer(&guide_rgb, matte, sw, sh, rp);
        }
        const std::string rgba_raw = src_rgba.tobytes();
        std::vector<render::segment::Rgba> px_f(sw * sh);
        for (std::size_t i = 0; i < sw * sh; ++i) {
            px_f[i] = {static_cast<float>(static_cast<unsigned char>(rgba_raw[i * 4])) / 255.0f,
                       static_cast<float>(static_cast<unsigned char>(rgba_raw[i * 4 + 1])) / 255.0f,
                       static_cast<float>(static_cast<unsigned char>(rgba_raw[i * 4 + 2])) / 255.0f,
                       static_cast<float>(static_cast<unsigned char>(rgba_raw[i * 4 + 3])) / 255.0f};
        }
        render::matting::decontaminate(px_f, sw, sh, matte, 3.0f, 70.0f);
        const bool keep_frame = !params.contains("keep_frame") || py_truthy(params["keep_frame"]);
        Json edges_used = Json();
        bool touches_pad_edge = false;
        if (target_frame != nullptr) {
            const double pad_mm = core::to_float(py_get(util::or_dict(py_get(source, "mapping")), "pad_mm", Json(genreq::kPadMm)));
            const double inset_mm = std::max(0.0, target_frame->border_mm + 0.6);
            const double box_w = std::max(1e-3, target_frame->rect.width.value() + 2 * pad_mm);
            const double box_h = std::max(1e-3, target_frame->rect.height.value() + 2 * pad_mm);
            // Match adopt_candidate's default fit="cover" placement geometry in page mm (handles rectangular & slanted tilt_mm frames).
            const double mm_per_px = std::max(box_w / std::max(1, w), box_h / std::max(1, h));
            const double placed_w_mm = w * mm_per_px;
            const double placed_h_mm = h * mm_per_px;
            const double page_x0_mm = target_frame->rect.x.value() - pad_mm - (placed_w_mm - box_w) * 0.5;
            const double page_y0_mm = target_frame->rect.y.value() - pad_mm - (placed_h_mm - box_h) * 0.5;

            bool allow_top = true, allow_right = true, allow_bottom = true, allow_left = true;
            const Json raw_edges = core::truthy_at(params, "breakout_edges") ? params["breakout_edges"] : py_get(panel, "breakout_edges");
            if (raw_edges.is_array() && !raw_edges.empty()) {
                allow_top = allow_right = allow_bottom = allow_left = false;
                Json norm_edges = Json::array();
                for (const Json& e : raw_edges) {
                    const std::string side = py_str(e);
                    if (side == "top") { allow_top = true; norm_edges.push_back("top"); }
                    else if (side == "right") { allow_right = true; norm_edges.push_back("right"); }
                    else if (side == "bottom") { allow_bottom = true; norm_edges.push_back("bottom"); }
                    else if (side == "left") { allow_left = true; norm_edges.push_back("left"); }
                }
                edges_used = std::move(norm_edges);
            }

            // Analytical inward signed-distance half-planes for the edges of the panel, classified by actual inward unit normal
            // (Sutherland-Hodgman slanted cuts rotate vertex order, so edge index 0 is not guaranteed to be the top edge!).
            const std::vector<core::Point> corners = core::shape(*target_frame);
            struct HalfPlane {
                double ax, ay, nx, ny;  // unit inward normal (nx, ny) pointing toward centroid
                int side;               // 0=top (ny>0), 1=right (nx<0), 2=bottom (ny<0), 3=left (nx>0)
            };
            std::vector<HalfPlane> planes;
            if (corners.size() >= 3) {
                const auto [cx_mm, cy_mm] = core::centroid(corners);
                for (std::size_t ei = 0; ei < corners.size(); ++ei) {
                    const core::Point& a_pt = corners[ei];
                    const core::Point& b_pt = corners[(ei + 1) % corners.size()];
                    const double ax = a_pt.x.value(), ay = a_pt.y.value();
                    const double dx = b_pt.x.value() - ax, dy = b_pt.y.value() - ay;
                    const double len = std::hypot(dx, dy);
                    if (len < 1e-6) continue;
                    double nx = -dy / len, ny = dx / len;
                    if ((cx_mm - ax) * nx + (cy_mm - ay) * ny < 0.0) {
                        nx = -nx;
                        ny = -ny;
                    }
                    int side = 0;
                    if (std::abs(ny) >= std::abs(nx)) {
                        side = ny >= 0.0 ? 0 : 2;  // +y inward = top edge; -y inward = bottom edge
                    } else {
                        side = nx <= 0.0 ? 1 : 3;  // -x inward = right edge; +x inward = left edge
                    }
                    planes.push_back({ax, ay, nx, ny, side});
                }
            }
            const auto signed_dists = [&](int px_x, int px_y, double& d_top, double& d_right, double& d_bottom, double& d_left, double& d_min) {
                const double mx = page_x0_mm + (static_cast<double>(px_x) + 0.5) * mm_per_px;
                const double my = page_y0_mm + (static_cast<double>(px_y) + 0.5) * mm_per_px;
                if (planes.size() >= 3) {
                    d_top = d_right = d_bottom = d_left = 1e9;
                    d_min = 1e9;
                    for (const HalfPlane& hp : planes) {
                        const double d = (mx - hp.ax) * hp.nx + (my - hp.ay) * hp.ny;
                        d_min = std::min(d_min, d);
                        if (hp.side == 0) d_top = std::min(d_top, d);
                        else if (hp.side == 1) d_right = std::min(d_right, d);
                        else if (hp.side == 2) d_bottom = std::min(d_bottom, d);
                        else d_left = std::min(d_left, d);
                    }
                } else {
                    d_left = mx - target_frame->rect.x.value();
                    d_right = (target_frame->rect.x.value() + target_frame->rect.width.value()) - mx;
                    d_top = my - target_frame->rect.y.value();
                    d_bottom = (target_frame->rect.y.value() + target_frame->rect.height.value()) - my;
                    d_min = std::min({d_top, d_right, d_bottom, d_left});
                }
            };

            // 1. Prune disconnected background noise islands in the gutter: any exterior foreground component (`matte >= 0.18`)
            //    must be 8-connected to the panel interior (`d_min >= -0.3 mm`).
            std::vector<std::uint8_t> connected(sw * sh, 0);
            std::vector<std::size_t> bfs;
            bfs.reserve(sw * sh / 2);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    double dt = 0, dr = 0, db = 0, dl = 0, dmin = 0;
                    signed_dists(x, y, dt, dr, db, dl, dmin);
                    const std::size_t idx = static_cast<std::size_t>(y) * sw + static_cast<std::size_t>(x);
                    if (dmin >= -0.3 && matte[idx] >= 0.18f) {
                        connected[idx] = 1;
                        bfs.push_back(idx);
                    }
                }
            }
            std::size_t head = 0;
            while (head < bfs.size()) {
                const std::size_t cur = bfs[head++];
                const int cy = static_cast<int>(cur / sw);
                const int cx = static_cast<int>(cur % sw);
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * sw + static_cast<std::size_t>(nx);
                        if (connected[nidx] == 0 && matte[nidx] >= 0.12f) {
                            connected[nidx] = 1;
                            bfs.push_back(nidx);
                        }
                    }
                }
            }

            // 2. Apply non-breakout edge clipping, disconnected exterior suppression, pad-edge cosine feathering, and keep_frame.
            const int taper_px = std::clamp(std::min(w, h) / 48, 4, 14);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const std::size_t idx = static_cast<std::size_t>(y) * sw + static_cast<std::size_t>(x);
                    double dt = 0, dr = 0, db = 0, dl = 0, dmin = 0;
                    signed_dists(x, y, dt, dr, db, dl, dmin);
                    if (keep_frame && dmin >= inset_mm) {
                        matte[idx] = 1.0f;
                        continue;
                    }
                    if (dmin < 0.0) {
                        if ((!allow_top && dt < 0.0) || (!allow_right && dr < 0.0) || (!allow_bottom && db < 0.0) || (!allow_left && dl < 0.0)) {
                            matte[idx] = 0.0f;
                            continue;
                        }
                        if (connected[idx] == 0) {
                            matte[idx] = 0.0f;
                            continue;
                        }
                        int border_dist = taper_px;
                        if (allow_top && dt < 0.0) border_dist = std::min(border_dist, y);
                        if (allow_bottom && db < 0.0) border_dist = std::min(border_dist, h - 1 - y);
                        if (allow_left && dl < 0.0) border_dist = std::min(border_dist, x);
                        if (allow_right && dr < 0.0) border_dist = std::min(border_dist, w - 1 - x);
                        if (border_dist <= 1 && matte[idx] >= 0.5f) touches_pad_edge = true;
                        if (border_dist < taper_px) {
                            const float ramp = static_cast<float>(0.5 * (1.0 - std::cos(3.14159265358979323846 * std::max(0, border_dist) / taper_px)));
                            matte[idx] *= ramp;
                        }
                    }
                }
            }
        }
        std::string out_raw(sw * sh * 4, '\0');
        double fg_count = 0.0;
        for (std::size_t i = 0; i < sw * sh; ++i) {
            const float a_val = std::clamp(matte[i] * px_f[i][3], 0.0f, 1.0f);
            if (a_val >= 0.5f) fg_count += 1.0;
            out_raw[i * 4] = static_cast<char>(static_cast<unsigned char>(std::clamp(std::lround(px_f[i][0] * 255.0f), 0L, 255L)));
            out_raw[i * 4 + 1] = static_cast<char>(static_cast<unsigned char>(std::clamp(std::lround(px_f[i][1] * 255.0f), 0L, 255L)));
            out_raw[i * 4 + 2] = static_cast<char>(static_cast<unsigned char>(std::clamp(std::lround(px_f[i][2] * 255.0f), 0L, 255L)));
            out_raw[i * 4 + 3] = static_cast<char>(static_cast<unsigned char>(std::clamp(std::lround(a_val * 255.0f), 0L, 255L)));
        }
        const render::Image cut_layer = render::Image::frombytes("RGBA", src_rgba.size(), out_raw);
        Json settings = Json::object({{"keep_frame", keep_frame}, {"box01", py_get(params, "box01")}});
        if (!edges_used.is_null()) settings["breakout_edges"] = edges_used;
        const std::string ref = store.put_bytes(formats::png_bytes(cut_layer), ".png");
        const std::string cand_id =
            "cd_" + studio::content_hash(Json::object({{"derive", kind}, {"from", source["asset"]}, {"params", settings}})).substr(7, 10);
        Json item = Json::object({{"id", cand_id},
                                  {"asset", ref},
                                  {"px", Json::array({cut_layer.width(), cut_layer.height()})},
                                  {"mode", "derive"},
                                  {"parent", source_id}});
        if (core::truthy_at(source, "mapping")) item["mapping"] = source["mapping"];
        item["origin"] = Json::object({{"kind", "genko"}, {"tool_id", "genko:cutout"}, {"params", settings}});
        ToolResult result = ops(a["project"], Json::array({Json::object({{"op", "import_candidates"},
                                                                         {"page", a["page"]},
                                                                         {"frame_id", a["frame_id"]},
                                                                         {"candidates", Json::array({item})}})}));
        if (!result.ok) return result;
        render::Image shown = render::Image::create("RGBA", cut_layer.size(), render::Ink{235, 235, 240, 255});
        shown.alpha_composite(cut_layer);
        render::Image shown_rgb = shown.convert("RGB");
        shown_rgb.thumbnail(render::Size{512, 512});
        const double fg_share = fg_count / std::max(1, cut_layer.width() * cut_layer.height());
        Json out_data = Json::object({{"candidate", cand_id},
                                      {"candidate_id", cand_id},
                                      {"kind", kind},
                                      {"parent", source_id},
                                      {"fg_share", core::py_round(fg_share, 4)},
                                      {"touches_pad_edge", touches_pad_edge},
                                      {"adopt", Json::object({{"candidate_id", cand_id}, {"to", "art"}, {"above_frames", true}, {"clip_to", "none"}})}});
        if (!edges_used.is_null()) out_data["breakout_edges"] = std::move(edges_used);
        return ToolResult(true, std::move(out_data), {}, {png(shown_rgb)});
    }
    const Json settings = render::filters::line_settings(params);
    const render::Image layer = render::filters::extract_lines(open_picture(*data), params);
    const std::string ref = store.put_bytes(formats::png_bytes(layer), ".png");
    const std::string cand_id = "cd_" + studio::content_hash(Json::object({{"derive", kind}, {"from", source["asset"]}, {"params", settings}})).substr(7, 10);
    Json item = Json::object({{"id", cand_id}, {"asset", ref}, {"px", Json::array({layer.width(), layer.height()})}, {"mode", "derive"}, {"parent", source_id}});
    if (core::truthy_at(source, "mapping")) item["mapping"] = source["mapping"];  // (placed as its parent: lines on lines)
    item["origin"] = Json::object({{"kind", "genko"}, {"tool_id", "genko:" + py_str(kind)}, {"params", settings}});
    ToolResult result = ops(a["project"], Json::array({Json::object({{"op", "import_candidates"}, {"page", a["page"]}, {"frame_id", a["frame_id"]},
                                                                     {"candidates", Json::array({item})}})}));
    if (!result.ok) return result;
    render::Image shown = render::Image::create("RGB", layer.size(), render::Ink{255, 255, 255});
    shown.paste(layer, render::Point{0, 0}, &layer);
    shown.thumbnail(render::Size{512, 512});
    const std::vector<long> hist = layer.split()[3].histogram();
    double inked = 0;
    for (std::size_t i = 128; i < hist.size(); ++i) inked += static_cast<double>(hist[i]);
    const double ink_share = inked / std::max(1, layer.width() * layer.height());
    return ToolResult(true, Json::object({{"candidate", cand_id}, {"kind", kind}, {"parent", source_id}, {"ink_share", core::py_round(ink_share, 4)},
                                          {"adopt", Json::object({{"candidate_id", cand_id}, {"to", "ink"}})}}),
                      {}, {png(shown)});
}

ToolResult StudioService::upscale(const Json& a) {
    if (py_truthy(a["background"])) {
        return job(a["project"], "upscale", [a](StudioService& service) {
            Json now = a;
            now["background"] = false;
            return service.upscale(now);
        });
    }
    const fs::path path = project_path(a["project"]);
    const core::Document doc = load_episode(path);
    const auto at = page_at(doc, a["page"]);
    if (!at) return fail(py_str(a["page"]) + " ページはない", "no_page", "/page");
    const core::Page& target = doc.page(*at);
    Json panel;
    try {
        const Json wanted_frame(py_str(a["frame_id"]));
        const core::Frame& frame = briefs::find_frame(target, wanted_frame);
        panel = frame.panel && py_truthy(*frame.panel) ? *frame.panel : Json::object();
    } catch (const core::PyUncaught& e) {
        if (e.type() != "KeyError" && e.type() != "IndexError") throw;
        return fail("コマ " + py_str(a["frame_id"]) + " はない", "no_frame", "/frame_id");
    }
    const Json source_id = py_truthy(a["candidate_id"]) ? a["candidate_id"] : py_get(util::or_dict(py_get(panel, "adopted")), "art");
    Json source;
    for (const Json& c : core::iterate(py_get(panel, "candidates", Json::array()))) {
        if (core::py_equals(py_get(c, "id"), source_id)) {
            source = c;
            break;
        }
    }
    if (source.is_null()) return fail("元の候補が無い（candidate_id を渡すか、先に採用する）", "no_candidate", "/candidate_id");
    const Json& method = a["method"];
    core::require_hashable(method);
    if (!core::py_equals(method, Json(upscale::kBuiltin)) && !core::py_equals(method, Json(upscale::kManga)) &&
        !(method.is_string() && (upscale::registered().contains(method.get<std::string>()) ||
                                 upscale::detected().contains(method.get<std::string>())))) {
        std::string names;
        for (const Json& u : upscale::available()) names += (names.empty() ? "" : ", ") + py_str(u["name"]);
        return fail("高解像度化の道具 " + py_str(method) + " は無い（使えるもの: " + names + "。道具の登録は人が genko studio upscaler add で行う）", "no_upscaler",
                    "/method");
    }
    storage::AssetStore store(path);
    const auto data = store.get_bytes(py_str(util::item(source, "asset")), ".png");
    if (!data) return fail("候補 " + py_str(source_id) + " の画像が assets/ に無い", "asset_missing", "/candidate_id");
    const double wanted = doc.spec.dpi.truthy() ? doc.spec.dpi.value() : 600.0;
    std::optional<double> now;
    for (const core::Layer* la : preflight::art_layers(target)) {
        const Json src = la->source && py_truthy(*la->source) ? *la->source : Json::object();
        if (core::py_equals(la->frame_id ? Json(*la->frame_id) : Json(), a["frame_id"]) && core::py_equals(py_get(src, "candidate"), source_id)) {
            now = preflight::layer_dpi(target, *la, store);
            break;
        }
    }
    Json scale = a["scale"];
    if (scale.is_null()) {
        if (!now || *now == 0.0) return fail("採用していない候補の倍率は決められない（scale を渡す）", "scale_required", "/scale");
        scale = core::py_min(upscale::kMaxScale, core::py_max(1.0, core::py_round(wanted / *now + 0.049, 1)));
    }
    const render::Image image = open_picture(*data);
    const double factor = core::to_float(scale);
    if (static_cast<double>(image.width()) * image.height() * (factor * factor) > static_cast<double>(kMaxImagePixels)) {
        return fail("拡大すると大きすぎる（" + std::to_string(image.width()) + "x" + std::to_string(image.height()) + " の " + py_str(scale) + " 倍）", "too_large",
                    "/scale");
    }
    render::Image big;
    try {
        big = upscale::enlarge(image, factor, py_str(method));
    } catch (const core::PyValueError& exc) {
        return fail(exc.what(), "upscale_failed", "/method");
    }
    // (the PNG on this thread; meanwhile, on another, the one shown and — when adopt places it next — the picture as the
    // drawing keeps it: neither reads what the other makes, so each is what it would be alone — render::side_by_side)
    const render::Size big_size = big.size();
    const bool keep = adopting_ && big.mode() != "RGBA";
    std::string bytes;
    render::Image kept;
    std::string shown;
    std::exception_ptr shown_failed;
    render::side_by_side(
        [&big, &kept, &shown, &shown_failed, keep] {
            if (keep) {
                try {
                    kept = big.convert("RGBA");
                } catch (...) {
                    kept = render::Image();  // (not kept: the drawing decodes the file, as any picture)
                }
            }
            try {
                render::Image small = big.convert("RGB");
                small.thumbnail(render::Size{512, 512});
                shown = png(small);
            } catch (...) {
                shown_failed = std::current_exception();  // (thrown where Python makes it: after the candidate is in)
            }
        },
        [&big, &bytes] { bytes = formats::png_bytes(big); });
    const std::string ref = store.put_bytes(bytes, ".png");
    bytes = std::string();
    // (written here from the pixels just made: placing it need not decode it again, nor the drawing)
    render::vouch_for_picture(path, ref);
    if (adopting_) render::keep_placed_picture(path, ref, big.mode() == "RGBA" ? std::move(big) : std::move(kept));
    big = render::Image();
    kept = render::Image();
    const std::string cand_id = "cd_" + studio::content_hash(Json::object({{"upscale", method}, {"from", source["asset"]}, {"scale", scale}})).substr(7, 10);
    const Json marker = Json::object({{"from", source_id}, {"from_px", Json::array({image.width(), image.height()})}, {"scale", factor}, {"method", method}});
    Json item = Json::object({{"id", cand_id}, {"asset", ref}, {"px", Json::array({big_size.width, big_size.height})}, {"mode", "upscale"}, {"parent", source_id},
                              {"upscaled", marker}});
    if (core::truthy_at(source, "mapping")) item["mapping"] = source["mapping"];
    item["origin"] = Json::object({{"kind", "genko"}, {"tool_id", "genko:upscale:" + py_str(method)}, {"params", Json::object({{"scale", factor}})}});
    bool known = false;
    for (const Json& c : core::iterate(py_get(panel, "candidates", Json::array()))) known = known || core::py_equals(py_get(c, "id"), Json(cand_id));
    if (!known) {
        ToolResult result = ops(a["project"], Json::array({Json::object({{"op", "import_candidates"}, {"page", a["page"]}, {"frame_id", a["frame_id"]},
                                                                         {"candidates", Json::array({item})}})}));
        if (!result.ok) return result;
    }
    const Json after = now && *now != 0.0 ? Json(core::py_round(*now * factor, 1)) : Json();
    if (shown_failed) std::rethrow_exception(shown_failed);
    return ToolResult(true, Json::object({{"candidate", cand_id}, {"candidate_id", cand_id}, {"parent", source_id}, {"px", Json::array({big_size.width, big_size.height})},
                                          {"scale", factor}, {"method", method}, {"dpi_before", now ? Json(*now) : Json()}, {"dpi_after", after},
                                          {"adopt", Json::object({{"candidate_id", cand_id}, {"page", a["page"]}, {"frame_id", a["frame_id"]}})},
                                          {"note", "拡大しただけで描き込みは増えない。作画の承認の後に採用すると、承認は取り直しになる"}}),
                      {}, {shown});
}

ToolResult StudioService::import_image(const Json& a) {
    const fs::path project = project_path(a["project"]);
    const Json& given_path = a["path"];
    const Json& png_base64 = a["png_base64"];
    if (given_path.is_null() == png_base64.is_null()) return fail("path か png_base64 のどちらか一方を渡す", "image_source", "/");
    std::string blob;
    if (!given_path.is_null()) {
        if (!given_path.is_string()) throw core::PyTypeError("expected str, bytes or os.PathLike object, not " + core::py_type_name(given_path));
        const std::string text = given_path.get<std::string>();
        fs::path source = core::path_from_utf8(text);
        source = source.is_absolute() ? source : root_ / source;
        std::error_code ec;
        const fs::path resolved = core::resolve_path(source);
        if (confine_) {
            bool under = false;
            auto p = resolved.begin();
            auto r = root_.begin();
            for (; r != root_.end() && p != resolved.end() && *p == *r; ++r, ++p) {
            }
            under = r == root_.end() && p != resolved.end();
            if (!under) return fail("path が --root の外: " + text, "outside_root", "/path");
        }
        if (!fs::is_regular_file(resolved, ec)) return fail("ファイルがない: " + text, "no_file", "/path");
        if (fs::file_size(resolved, ec) > kMaxImportBytes) return fail("画像が大きすぎる（64MB まで）", "too_large", "/path");
        blob = storage::read_file(resolved);
    } else {
        const Json text = core::py_or(png_base64, Json(""));
        if (!text.is_string()) throw core::PyTypeError("argument should be a bytes-like object or ASCII string, not '" + core::py_type_name(text) + "'");
        const auto decoded = b64decode_validate(text.get<std::string>());
        if (!decoded) return fail("png_base64 が base64 ではない", "bad_base64", "/png_base64");
        blob = *decoded;
    }
    try {
        render::verify_picture(blob);
    } catch (const core::OpError& exc) {
        throw core::ApplyError(exc.what());
    }
    const render::Image img = open_picture(blob);
    static const std::string kPng("\x89PNG\r\n\x1a\n", 8);
    const std::string stored = blob.compare(0, kPng.size(), kPng) == 0 ? blob : picture_png(img);
    const std::string ref = storage::AssetStore(project).put_bytes(stored, ".png");
    return ToolResult(true, Json::object({{"asset", ref}, {"px", Json::array({img.width(), img.height()})}, {"mode", std::string(img.mode())}}));
}

}  // namespace genko::service
