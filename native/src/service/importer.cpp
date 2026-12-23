#include "service/importer.hpp"

#include <cmath>
#include <fstream>
#include <sstream>
#include <system_error>

#include "core/error.hpp"
#include "core/paths.hpp"
#include "core/pyconv.hpp"
#include "core/pynum.hpp"
#include "core/pyops.hpp"
#include "formats/pillow_save.hpp"
#include "render/matting.hpp"
#include "render/png.hpp"
#include "render/poisson.hpp"
#include "render/segment/segment.hpp"
#include "render/selection_ext.hpp"
#include "service/guide.hpp"
#include "service/service_util.hpp"
#include "service/sheets.hpp"
#include "service/worklist.hpp"
#include "storage/asset_store.hpp"
#include "storage/fsutil.hpp"

namespace genko::service::importer {

namespace fs = std::filesystem;
using core::py_get;
using core::py_str;
using core::py_truthy;

namespace {

fs::path resolved(const fs::path& path) { return core::resolve_path(path); }

bool strictly_under(const fs::path& path, const fs::path& root) {
    auto p = path.begin();
    for (auto r = root.begin(); r != root.end(); ++r, ++p) {
        if (r->empty() && std::next(r) == root.end()) break;
        if (p == path.end() || *p != *r) return false;
    }
    for (; p != path.end(); ++p) {
        if (!p->empty()) return true;
    }
    return false;
}

std::string at(std::size_t index, const char* rest = "") { return "/images/" + std::to_string(index) + rest; }

double density(const render::Image& edges, const std::vector<std::array<double, 4>>& boxes01) {
    const int w = edges.width();
    const int h = edges.height();
    double total = 0;
    double count = 0;
    for (const auto& [x, y, bw, bh] : boxes01) {
        const int x0 = static_cast<int>(core::py_trunc(x * w));
        const int y0 = static_cast<int>(core::py_trunc(y * h));
        const render::Box box{x0, y0, std::max(x0 + 1, static_cast<int>(core::py_trunc((x + bw) * w))),
                              std::max(y0 + 1, static_cast<int>(core::py_trunc((y + bh) * h)))};
        const render::Image region = edges.crop(box);
        const std::vector<long> hist = region.histogram();
        for (std::size_t i = 64; i < hist.size(); ++i) count += static_cast<double>(hist[i]);
        total += static_cast<double>(region.width()) * region.height();
    }
    return total != 0 ? count / total : 0.0;
}

std::vector<std::array<double, 4>> boxes_of(const std::vector<Json>& values) {
    std::vector<std::array<double, 4>> out;
    for (const Json& v : values) {
        const std::vector<double> b = core::unpack_floats(v, 4);
        out.push_back({b[0], b[1], b[2], b[3]});
    }
    return out;
}

std::optional<double> aspect_of(const Json& request) {
    const Json size = core::py_or(py_get(request, "size"), Json::object());
    const Json px = py_get(size, "suggested_px");
    if (core::truthy_at(size, "frame_mm")) {
        const auto wh = core::unpack_values(size["frame_mm"], 2);
        const double pad = core::to_float(core::py_or(py_get(size, "pad_mm"), Json(0)));
        return (core::to_float(wh[0]) + 2 * pad) / (core::to_float(wh[1]) + 2 * pad);
    }
    if (py_truthy(px)) return core::to_float(core::subscript(px, 0)) / core::to_float(core::subscript(px, 1));
    return std::nullopt;
}

Json face_box(const Json& item, std::size_t index) {
    const Json box = item.is_object() ? py_get(item, "face_box01") : Json();
    if (box.is_null()) return Json();
    std::vector<double> v;
    try {
        v = core::unpack_floats(box, 4);
    } catch (const core::Error&) {
        throw ImportError("face_box01 は [x, y, 幅, 高さ]（画像の中の 0〜1）", at(index, "/face_box01"));
    }
    const double x = v[0], y = v[1], w = v[2], h = v[3];
    if (!(0 <= x && x < 1 && 0 <= y && y < 1 && 0 < w && w <= 1 - x + 1e-6 && 0 < h && h <= 1 - y + 1e-6)) {
        throw ImportError("face_box01 は画像の中に収める（0〜1）", at(index, "/face_box01"));
    }
    return Json::array({core::py_round(x, 4), core::py_round(y, 4), core::py_round(w, 4), core::py_round(h, 4)});
}

}  // namespace

fs::path inbox(const fs::path& project) { return project / "studio" / "inbox"; }

std::string read_source(const fs::path& project, const Json& item, std::size_t index) {
    if (!item.is_object()) throw ImportError("画像は {file} か {asset} のオブジェクト", at(index));
    if (core::truthy_at(item, "file") == core::truthy_at(item, "asset")) throw ImportError("file か asset のどちらか一方を渡す", at(index));
    if (core::truthy_at(item, "file")) {
        const fs::path root = resolved(inbox(project));
        const fs::path raw = core::path_from_utf8(py_str(item["file"]));
        const fs::path path = resolved(raw.is_absolute() ? raw : project / raw);
        if (!strictly_under(path, root)) throw ImportError("file は studio/inbox/ の中だけ: " + py_str(item["file"]), at(index, "/file"));
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) throw ImportError("ファイルがない: " + py_str(item["file"]), at(index, "/file"));
        if (fs::file_size(path, ec) > kMaxBytes) throw ImportError("画像が大きすぎる（30 MB まで）", at(index, "/file"));
        return storage::read_file(path);
    }
    const std::string ref = py_str(item["asset"]);
    std::optional<std::string> data;
    if (ref.rfind("sha256:", 0) == 0) data = storage::AssetStore(project).get_bytes(ref, ".png");
    if (!data) throw ImportError("asset " + ref + " が assets/ にない（先にアップロードする）", at(index, "/asset"));
    return *data;
}

std::tuple<std::string, std::pair<int, int>, render::Image> normalize(const std::string& blob, std::size_t index) {
    if (blob.size() > kMaxBytes) throw ImportError("画像が大きすぎる（30 MB まで）", at(index));
    render::Size size;
    // (bytes that are no picture: Pillow's words, its BytesIO's address left out — SPEC COMP-01a)
    const auto unreadable = [index](const std::exception& exc) -> ImportError {
        const auto* error = dynamic_cast<const core::Error*>(&exc);
        const std::string why = error != nullptr && error->code() == "unidentified_image" ? std::string("cannot identify image file <_io.BytesIO object>")
                                                                                         : std::string(exc.what());
        return ImportError("画像として読めない: " + why, at(index));
    };
    try {
        size = render::picture_size(blob);
        if (render::unported_image_format(blob)) throw core::Error("format", "cannot identify image file");
    } catch (const std::exception& exc) {
        throw unreadable(exc);
    }
    // (the size its header says, before its pixels are read: Python's verify() does not read them either, and a
    // picture past the limit is refused without the memory its pixels would take)
    if (static_cast<std::int64_t>(size.width) * size.height > kMaxPixels) {
        throw ImportError("画素数が多すぎる: " + std::to_string(size.width) + "x" + std::to_string(size.height) + "（64 MP まで）", at(index));
    }
    try {
        (void)render::open_image(blob, render::kPillowOpenLimits);  // (Image.verify(): the picture holds what it says)
    } catch (const std::exception& exc) {
        throw unreadable(exc);
    }
    render::Image image = open_picture(blob);
    std::string out = blob;
    static const std::string kPng("\x89PNG\r\n\x1a\n", 8);
    if (blob.compare(0, kPng.size(), kPng) != 0) {
        const std::string_view mode = image.mode();
        const bool keep = mode == "RGB" || mode == "RGBA" || mode == "L" || mode == "LA";
        out = formats::png_bytes(keep ? image : image.convert("RGB"));
    }
    return {std::move(out), {size.width, size.height}, std::move(image)};
}

Json check_origin(const Json& origin, std::size_t index) {
    if (!origin.is_object()) throw ImportError("origin（来歴）が要る: {kind, tool_id, model, prompt, …}", at(index, "/origin"));
    Json out = Json::object();
    for (const auto& [key, value] : origin.items()) {
        if (key == "kind" || key == "tool_id" || key == "tool" || key == "model" || key == "prompt" || key == "params" || key == "refs_used" ||
            key == "note") {
            out[key] = value;
        }
    }
    if (!out.contains("kind")) out["kind"] = "agent";
    if (!core::is_one_of(out["kind"], {"agent", "human", "self", "fixture", "genko"})) {  // (`in` a tuple: no hashing)
        throw ImportError("origin.kind は agent, human, self, fixture, genko のどれか", at(index, "/origin/kind"));
    }
    out["reported"] = out["kind"] == "agent";
    return out;
}

Json metrics(const render::Image& image, const Json& request) {
    const auto aspect = aspect_of(request);
    const int w = image.width();
    const int h = image.height();
    Json out = Json::object({{"px", Json::array({w, h})}});
    if (aspect && *aspect != 0.0) out["aspect_error"] = core::py_round(std::abs(std::log((static_cast<double>(w) / h) / *aspect)), 3);
    const double ratio = aspect && *aspect != 0.0 ? *aspect : static_cast<double>(w) / h;
    const std::array<int, 2> size = ratio >= 1
        ? std::array<int, 2>{kThumb, std::max(1, static_cast<int>(core::py_round_int(kThumb / ratio)))}
        : std::array<int, 2>{std::max(1, static_cast<int>(core::py_round_int(kThumb * ratio))), kThumb};
    const render::Image small = guide::fit_cover(image.convert("L"), size);
    const std::vector<long> hist = small.histogram();
    double weighted = 0;
    for (std::size_t i = 0; i < hist.size(); ++i) weighted += static_cast<double>(i) * static_cast<double>(hist[i]);
    out["luminance"] = core::py_round(weighted / (255.0 * size[0] * size[1]), 3);
    const render::Image edges = small.filter(render::Filter::find_edges());
    const double overall = density(edges, {{0, 0, 1, 1}});
    out["edge_density"] = core::py_round(overall, 4);
    std::vector<Json> keep;
    for (const Json& k : core::iterate(core::py_or(py_get(request, "keepout"), Json::array()))) keep.push_back(util::item(k, "box01"));
    if (!keep.empty()) out["keepout_busy"] = overall != 0.0 ? Json(core::py_round(density(edges, boxes_of(keep)) / overall, 3)) : Json(0.0);
    std::vector<Json> bodies;
    const std::vector<Json> req_figs = core::iterate(core::py_or(py_get(request, "figures"), Json::array()));
    for (const Json& f : req_figs) bodies.push_back(util::item(f, "body01"));
    if (!bodies.empty() && overall != 0.0) {
        out["guide_follow"] = core::py_round(core::py_min(3.0, density(edges, boxes_of(bodies)) / overall) / 3.0, 3);
    }
    if (!req_figs.empty() && size[0] >= 16 && size[1] >= 16) {
        // Domain 6.2: Auto-detect candidate person & face bounding boxes (`suggested_regions`) by combining
        // edge energy and superpixel saliency inside an expanded window around each requested figure prior.
        const render::Image small_rgb_img = guide::fit_cover(image.convert("RGB"), size);
        const std::size_t sw = static_cast<std::size_t>(small_rgb_img.width());
        const std::size_t sh = static_cast<std::size_t>(small_rgb_img.height());
        const std::string rgb_raw = small_rgb_img.tobytes();
        render::segment::RgbImage seg_rgb(sw, sh);
        for (std::size_t i = 0; i < sw * sh; ++i) {
            seg_rgb.px[i] = {static_cast<float>(static_cast<unsigned char>(rgb_raw[i * 3])) / 255.0f,
                             static_cast<float>(static_cast<unsigned char>(rgb_raw[i * 3 + 1])) / 255.0f,
                             static_cast<float>(static_cast<unsigned char>(rgb_raw[i * 3 + 2])) / 255.0f};
        }
        const std::vector<float> sal = render::segment::saliency(seg_rgb);
        const std::string edge_raw = edges.tobytes();
        std::vector<float> energy(sw * sh, 0.0f);
        for (std::size_t i = 0; i < sw * sh; ++i) {
            const float e = static_cast<float>(static_cast<unsigned char>(edge_raw[i])) / 255.0f;
            const float s = i < sal.size() ? sal[i] : 0.0f;
            energy[i] = 0.55f * e + 0.45f * s;
        }
        const float thresh = std::max(0.18f, render::segment::otsu(energy) * 0.85f);
        const auto refine_box = [&](const std::array<double, 4>& prior, double pad_share, bool is_body) -> std::pair<std::array<double, 4>, double> {
            const double wx0 = std::clamp(prior[0] - prior[2] * pad_share, 0.0, 0.98);
            const double wy0 = std::clamp(prior[1] - prior[3] * pad_share, 0.0, 0.98);
            const double wx1 = std::clamp(prior[0] + prior[2] * (1.0 + pad_share), wx0 + 0.02, 1.0);
            const double wy1 = std::clamp(prior[1] + prior[3] * (1.0 + pad_share), wy0 + 0.02, 1.0);
            const int ix0 = std::clamp(static_cast<int>(std::floor(wx0 * static_cast<double>(sw))), 0, static_cast<int>(sw) - 1);
            const int iy0 = std::clamp(static_cast<int>(std::floor(wy0 * static_cast<double>(sh))), 0, static_cast<int>(sh) - 1);
            const int ix1 = std::clamp(static_cast<int>(std::ceil(wx1 * static_cast<double>(sw))), ix0 + 1, static_cast<int>(sw));
            const int iy1 = std::clamp(static_cast<int>(std::ceil(wy1 * static_cast<double>(sh))), iy0 + 1, static_cast<int>(sh));
            const int win_w = std::max(1, ix1 - ix0);
            const int win_h = std::max(1, iy1 - iy0);
            std::vector<int> col_hits(static_cast<std::size_t>(win_w), 0);
            std::vector<int> row_hits(static_cast<std::size_t>(win_h), 0);
            int hits = 0;
            for (int y = iy0; y < iy1; ++y) {
                for (int x = ix0; x < ix1; ++x) {
                    if (energy[static_cast<std::size_t>(y) * sw + static_cast<std::size_t>(x)] >= thresh) {
                        ++col_hits[static_cast<std::size_t>(x - ix0)];
                        ++row_hits[static_cast<std::size_t>(y - iy0)];
                        ++hits;
                    }
                }
            }
            const int win_area = std::max(1, win_w * win_h);
            if (hits < std::max(6, win_area / 25)) {
                return {prior, 0.45};
            }
            // Reject thin horizontal background lines (railings/horizons) at column outskirts by requiring sustained vertical support.
            const int min_col = std::max(2, win_h / (is_body ? 8 : 12));
            const int min_row = std::max(2, win_w / 14);
            int min_x = ix1, max_x = ix0;
            for (int x = ix0; x < ix1; ++x) {
                if (col_hits[static_cast<std::size_t>(x - ix0)] >= min_col) {
                    min_x = std::min(min_x, x);
                    max_x = std::max(max_x, x + 1);
                }
            }
            int min_y = iy1, max_y = iy0;
            for (int y = iy0; y < iy1; ++y) {
                if (row_hits[static_cast<std::size_t>(y - iy0)] >= min_row) {
                    min_y = std::min(min_y, y);
                    max_y = std::max(max_y, y + 1);
                }
            }
            if (max_x <= min_x || max_y <= min_y) {
                return {prior, 0.45};
            }
            const double dx = static_cast<double>(min_x) / static_cast<double>(sw);
            const double dy = static_cast<double>(min_y) / static_cast<double>(sh);
            const double dw = static_cast<double>(max_x - min_x) / static_cast<double>(sw);
            const double dh = static_cast<double>(max_y - min_y) / static_cast<double>(sh);
            // Blend 70% detected support with 30% structural prior and cap horizontal body inflation on wide shots.
            const double bx = std::clamp(0.70 * dx + 0.30 * prior[0], 0.0, 0.96);
            const double by = std::clamp(0.70 * dy + 0.30 * prior[1], 0.0, 0.96);
            double bw = std::clamp(0.70 * dw + 0.30 * prior[2], 0.04, 1.0 - bx);
            if (is_body) bw = std::min(bw, std::max(0.04, prior[2] * 1.28));
            const double bh = std::clamp(0.70 * dh + 0.30 * prior[3], 0.04, 1.0 - by);
            const double conf = std::clamp(0.50 + 0.45 * std::min(1.0, static_cast<double>(hits) / (win_area * 0.25)), 0.50, 0.95);
            return {{bx, by, bw, bh}, conf};
        };
        Json suggested = Json::array();
        for (const Json& f : req_figs) {
            if (!f.is_object() || !core::truthy_at(f, "body01") || !core::truthy_at(f, "head01")) continue;
            const auto b_vec = core::unpack_floats(f["body01"], 4);
            const auto h_vec = core::unpack_floats(f["head01"], 4);
            const auto [body_box, body_conf] = refine_box({b_vec[0], b_vec[1], b_vec[2], b_vec[3]}, 0.18, true);
            const auto [head_box, head_conf] = refine_box({h_vec[0], h_vec[1], h_vec[2], h_vec[3]}, 0.22, false);
            const Json ch = py_get(f, "char");
            suggested.push_back(Json::object({{"kind", "person"},
                                              {"char", ch},
                                              {"box01", Json::array({core::py_round(body_box[0], 4), core::py_round(body_box[1], 4),
                                                                     core::py_round(body_box[2], 4), core::py_round(body_box[3], 4)})},
                                              {"confidence", core::py_round(body_conf, 2)}}));
            suggested.push_back(Json::object({{"kind", "face"},
                                              {"char", ch},
                                              {"box01", Json::array({core::py_round(head_box[0], 4), core::py_round(head_box[1], 4),
                                                                     core::py_round(head_box[2], 4), core::py_round(head_box[3], 4)})},
                                              {"confidence", core::py_round(head_conf, 2)}}));
        }
        if (!suggested.empty()) out["suggested_regions"] = std::move(suggested);
    }
    return out;
}

double rank_key(const Json& m) {
    const double aspect_error = core::to_float(py_get(m, "aspect_error", Json(0)));
    const double busy = core::to_float(py_get(m, "keepout_busy", Json(1.0)));
    const double follow = core::to_float(py_get(m, "guide_follow", Json(0.33)));
    return core::py_round(aspect_error * 2 + core::py_max(0.0, busy - 1.0) - follow, 4);
}

std::string candidate_id(const std::string& request_id, const std::string& asset) {
    return "cd_" + worklist::sha256_hex(request_id + ":" + asset).substr(0, 10);
}

namespace {

// Domain 4: Pixel-locked compositing / Poisson seamless cloning for inpaint requests so unmasked pixels remain 100%
// bit-for-bit identical to source.png (preventing non-masked character/background drift from maskless edit models).
std::optional<std::pair<render::Image, std::string>> lock_inpaint_pixels(const fs::path& project, const Json& request,
                                                                         const Json& item, const render::Image& generated) {
    if (!core::py_equals(py_get(request, "mode"), Json("inpaint"))) return std::nullopt;
    if (item.is_object() && item.contains("lock_unmasked") && !py_truthy(item["lock_unmasked"])) return std::nullopt;
    const std::string req_id = py_str(util::item(request, "id"));
    const fs::path req_dir = project / "studio" / "requests" / core::path_from_utf8(req_id);
    std::error_code ec;
    if (!fs::is_regular_file(req_dir / "source.png", ec) || !fs::is_regular_file(req_dir / "mask.png", ec)) {
        return std::nullopt;
    }
    const render::Image src_orig = open_picture(storage::read_file(req_dir / "source.png"));
    const render::Image mask_raw = open_picture(storage::read_file(req_dir / "mask.png")).convert("L");
    const int w = src_orig.width();
    const int h = src_orig.height();
    if (w <= 2 || h <= 2) return std::nullopt;
    const render::Image mask_img = mask_raw.size() == src_orig.size() ? mask_raw : mask_raw.resize(src_orig.size());
    const render::Image gen_resized =
        generated.size() == src_orig.size() ? generated : generated.resize(src_orig.size(), render::Resample::Lanczos);
    const std::string blend =
        item.is_object() && core::truthy_at(item, "blend") ? py_str(item["blend"]) : std::string("feather");
    const std::size_t sw = static_cast<std::size_t>(w);
    const std::size_t sh = static_cast<std::size_t>(h);
    const std::vector<float> mask_f = render::selection_ext::from_l(mask_img);
    bool any_masked = false;
    for (float v : mask_f) {
        if (v > 0.05f) {
            any_masked = true;
            break;
        }
    }
    if (!any_masked) return std::nullopt;

    const bool has_alpha = src_orig.mode() == "RGBA" || src_orig.mode() == "LA";
    const render::Image src_rgb = src_orig.convert("RGB");
    const render::Image gen_rgb = gen_resized.convert("RGB");
    const std::string src_bytes = src_rgb.tobytes();
    const std::string gen_bytes = gen_rgb.tobytes();
    std::string out_bytes = src_bytes;  // Start with exact source bytes so outside support is bit-for-bit preserved!

    if (blend == "poisson") {
        const std::vector<float> dilated = render::matting::morph(mask_f, sw, sh, 4, true);
        std::vector<bool> hole(sw * sh, false);
        for (std::size_t y = 1; y + 1 < sh; ++y) {
            for (std::size_t x = 1; x + 1 < sw; ++x) {
                hole[y * sw + x] = dilated[y * sw + x] > 0.5f;
            }
        }
        std::vector<float> src_f(sw * sh * 3), gen_f(sw * sh * 3);
        for (std::size_t k = 0; k < sw * sh * 3; ++k) {
            src_f[k] = static_cast<float>(static_cast<unsigned char>(src_bytes[k])) / 255.0f;
            gen_f[k] = static_cast<float>(static_cast<unsigned char>(gen_bytes[k])) / 255.0f;
        }
        const std::vector<float> cloned = render::poisson::seamless_clone(sw, sh, 3, gen_f, src_f, hole);
        for (std::size_t idx = 0; idx < sw * sh; ++idx) {
            if (!hole[idx]) continue;  // Strictly untouched outside hole
            for (std::size_t c = 0; c < 3; ++c) {
                const int val = static_cast<int>(std::clamp(std::lround(cloned[idx * 3 + c] * 255.0f), 0L, 255L));
                out_bytes[idx * 3 + c] = static_cast<char>(static_cast<unsigned char>(val));
            }
        }
    } else {
        // Strict support-bounded feather: 100% new inside mask, smooth transition across 6 px halo, 0% outside 8 px dilation.
        const std::vector<float> support = render::matting::morph(mask_f, sw, sh, 8, true);
        const std::vector<float> grown = render::matting::morph(mask_f, sw, sh, 2, true);
        const std::vector<float> blurred = render::matting::gaussian_blur(grown, sw, sh, 3.0f);
        for (std::size_t idx = 0; idx < sw * sh; ++idx) {
            if (support[idx] <= 0.0f) continue;  // Strictly untouched outside 8-px support!
            const float a = mask_f[idx] >= 0.98f ? 1.0f : std::clamp(blurred[idx], 0.0f, 1.0f);
            if (a <= 0.0f) continue;
            for (std::size_t c = 0; c < 3; ++c) {
                const float sv = static_cast<float>(static_cast<unsigned char>(src_bytes[idx * 3 + c]));
                const float gv = static_cast<float>(static_cast<unsigned char>(gen_bytes[idx * 3 + c]));
                const int val = static_cast<int>(std::clamp(std::lround(sv * (1.0f - a) + gv * a), 0L, 255L));
                out_bytes[idx * 3 + c] = static_cast<char>(static_cast<unsigned char>(val));
            }
        }
    }

    render::Image merged = render::Image::frombytes("RGB", src_orig.size(), out_bytes);
    if (has_alpha) {
        render::Image rgba = merged.convert("RGBA");
        rgba.putalpha(src_orig.convert("RGBA").getchannel(3));
        merged = std::move(rgba);
    }
    return std::make_pair(std::move(merged), blend);
}

}  // namespace

std::pair<Json, std::optional<render::Image>> prepare(const fs::path& project, const Json& request, const Json& images) {
    if (!images.is_array() || images.empty()) throw ImportError("images は 1 枚以上の配列", "/images");
    if (images.size() > kMaxImages) throw ImportError("1 回に取り込めるのは " + std::to_string(kMaxImages) + " 枚まで", "/images");
    storage::AssetStore store(project);
    Json items = Json::array();
    std::optional<render::Image> first;
    for (std::size_t i = 0; i < images.size(); ++i) {
        const Json& item = images[i];
        const Json origin = check_origin(item.is_object() ? py_get(item, "origin") : Json(), i);
        auto [blob, size, image] = normalize(read_source(project, item, i), i);
        std::optional<std::string> locked_blend;
        if (auto locked = lock_inpaint_pixels(project, request, item, image)) {
            image = std::move(locked->first);
            locked_blend = std::move(locked->second);
            size = {image.width(), image.height()};
            blob = formats::png_bytes(image);
        }
        const std::string ref = store.put_bytes(blob, ".png");
        Json measured = metrics(image, request);
        if (locked_blend) {
            measured["pixel_locked"] = true;
            measured["blend"] = *locked_blend;
        }
        measured["rank"] = rank_key(measured);
        Json entry = Json::object({{"id", candidate_id(py_str(util::item(request, "id")), ref)},
                                   {"asset", ref},
                                   {"px", Json::array({size.first, size.second})},
                                   {"mode", py_get(request, "mode", Json("new"))},
                                   {"parent", py_get(request, "parent")},
                                   {"origin", origin},
                                   {"metrics", std::move(measured)}});
        const Json face = face_box(item, i);
        if (py_truthy(face)) entry["face_box01"] = face;
        items.push_back(std::move(entry));
        if (!first) first = std::move(image);
    }
    return {std::move(items), std::move(first)};
}

}  // namespace genko::service::importer
