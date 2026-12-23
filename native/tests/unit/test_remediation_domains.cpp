// Comprehensive verification across Domains 1–8 of the Genko Studio single-panel manga quality remediation:
// - Domain 1: Continuous AM/FM halftone & grayscale modes, manga_rich 6-step preset, guided descreening,
//             8-connected hysteresis thin-line tracking, and silhouette-aware GrabCut clothes_value + hair-safe face_mask.
// - Domain 2: Builtin tool presets (google:nano-banana 2K, suggested_crop01, white-paper sketch2d.png),
//             crop01="auto", same-page neighbor context (guides/page_context.png), backward cross-cutaway previous_art.
// - Domain 3: Frame breakout (above_frames Z-order over panel borders/gutters & under balloons, .genko persistence,
//             overflow_pad_mm, and derive(kind="cutout")).
// - Domain 4: Non-destructive pixel-locked inpainting (100% bit-exact outside dilated+feathered mask).
// - Domain 5: Halo-free manga lineart upscaler (genko_manga: zero white overshoot/ringing around black ink lines).
// - Domain 6: Normalized 0..1 coordinate grid (render kind="grid01"), suggested_regions & regions="auto",
//             declarative 3D panel_place, and submit_name(auto_rough=true).
// - Domain 7: allow_border_overlap, organic G-pen balloon outlines in bible.lettering, font_kanji_fallback lint,
//             and finish_page(move_misread=true, skip_art_fx=true).
// - Domain 8: Uninterrupted autonomy="review_at_end" pipeline (zero audit violations), batch page_requests & take_page_art,
//             and non-destructive 1-panel replacement preserving all sibling panels byte-for-byte.

#include <QtTest>

#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "core/command_bus.hpp"
#include "core/json.hpp"
#include "core/model.hpp"
#include "core/paths.hpp"
#include "core/pyconv.hpp"
#include "core/pyops.hpp"
#include "formats/pillow_save.hpp"
#include "render/draw.hpp"
#include "render/image.hpp"
#include "render/ops_registry.hpp"
#include "render/page.hpp"
#include "render/png.hpp"
#include "render/screentone.hpp"
#include "service/book.hpp"
#include "service/evaluate.hpp"
#include "service/human_service.hpp"
#include "service/studio_service.hpp"
#include "storage/asset_store.hpp"
#include "storage/fsutil.hpp"
#include "studio/files.hpp"
#include "testsupport.hpp"

using genko::core::Document;
using genko::core::Json;
using genko::core::Num;
using genko::service::HumanService;
using genko::service::StudioService;
using genko::service::ToolResult;
namespace fs = std::filesystem;
namespace render = genko::render;

namespace {

fs::path utf8_path(const QString& text) { return genko::core::path_from_utf8(text.toStdString()); }
fs::path utf8_path(const Json& text) { return genko::core::path_from_utf8(text.get<std::string>()); }

Json fixture(const std::string& name) {
    return genko::core::parse_python_json(
        genko::storage::read_file(utf8_path(genko::test::repo_root()) / "native" / "tests" / "fixtures" / "studio" / "demo4" / name));
}

Json script_for_pages(int max_page) {
    Json script = fixture("script.json");
    Json scenes = Json::array();
    for (const Json& sc : script["scenes"]) {
        Json kept = Json::array();
        for (const Json& b : sc["beats"]) {
            if (b["page"].get<int>() <= max_page) kept.push_back(b);
        }
        if (!kept.empty()) {
            Json copy = sc;
            copy["beats"] = std::move(kept);
            scenes.push_back(std::move(copy));
        }
    }
    script["scenes"] = std::move(scenes);
    return script;
}

std::uint8_t luma_at(const render::Image& img, int x, int y) {
    const std::vector<double> p = img.getpixel(x, y);
    if (p.size() >= 3) return static_cast<std::uint8_t>(std::clamp(std::lround(0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]), 0L, 255L));
    return static_cast<std::uint8_t>(std::clamp(std::lround(p[0]), 0L, 255L));
}

render::Image synthetic_character_panel(int w, int h, std::uint8_t bg_val = 212, std::uint8_t body_val = 92) {
    std::string raw(static_cast<std::size_t>(w) * h * 3, static_cast<char>(bg_val));
    auto put_rgb = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        if (x < 0 || x >= w || y < 0 || y >= h) return;
        const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 3;
        raw[idx] = static_cast<char>(r);
        raw[idx + 1] = static_cast<char>(g);
        raw[idx + 2] = static_cast<char>(b);
    };
    const int cx = w / 2;
    const int head_cy = static_cast<int>(h * 0.28);
    const int head_r = std::max(10, std::min(w, h) / 7);
    // Torso silhouette centered horizontally in lower half (narrower than full width so left/right sky remains visible)
    for (int y = head_cy + head_r / 2; y < static_cast<int>(h * 0.90); ++y) {
        const int half_w = std::max(12, w / 6);
        for (int x = cx - half_w; x <= cx + half_w; ++x) {
            const bool outline = (x == cx - half_w || x == cx + half_w);
            const std::uint8_t v = outline ? 15 : body_val;
            put_rgb(x, y, v, v, v);
        }
    }
    // Face circle (skin = 190) with dark bangs (28) in top third of head
    for (int y = head_cy - head_r; y <= head_cy + head_r; ++y) {
        for (int x = cx - head_r; x <= cx + head_r; ++x) {
            const int dx = x - cx;
            const int dy = y - head_cy;
            const int d2 = dx * dx + dy * dy;
            if (d2 > head_r * head_r) continue;
            if (d2 >= (head_r - 2) * (head_r - 2)) {
                put_rgb(x, y, 12, 12, 12);
            } else if (y < head_cy - head_r / 5) {
                put_rgb(x, y, 28, 28, 28);  // dark hair bangs inside face region
            } else {
                put_rgb(x, y, 190, 190, 190);  // face skin
            }
        }
    }
    return render::Image::frombytes("RGB", render::Size{w, h}, raw);
}

std::string write_inbox_png(const Json& req_reply, const std::string& filename, const render::Image& img) {
    const fs::path inbox_dir = utf8_path(req_reply["inbox"]);
    fs::create_directories(inbox_dir);
    const fs::path full = inbox_dir / genko::core::path_from_utf8(filename);
    genko::storage::write_atomic(full, genko::formats::png_bytes(img));
    const std::string req_id = req_reply.contains("request_id") ? req_reply["request_id"].get<std::string>()
                                                                : req_reply["request"]["id"].get<std::string>();
    return "studio/inbox/" + req_id + "/" + filename;
}

Json agent_origin(const std::string& tool_id = "google:nano-banana") {
    return Json::object({{"kind", "agent"}, {"tool_id", tool_id}, {"model", "nano-banana-2"}, {"prompt", "manga test"}});
}

}  // namespace

class TestRemediationDomains : public QObject {
    Q_OBJECT

private slots:
    void domain1MonochromeScreentoneAndGrabcut() {
        const int w = 240;
        const int h = 120;
        std::string gray_bytes(static_cast<std::size_t>(w) * h, '\0');
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                gray_bytes[static_cast<std::size_t>(y) * w + x] = static_cast<char>(std::clamp((x * 255) / (w - 1), 0, 255));
            }
        }
        // Add a strong line anchor transitioning into a faint eyelash-like thin line inside a mid-dark shadow patch (142),
        // plus an isolated weak pixel of the same brightness (115) not connected to the anchor.
        for (int y = 30; y < 90; ++y) {
            for (int x = 90; x < 150; ++x) gray_bytes[static_cast<std::size_t>(y) * w + x] = static_cast<char>(142);
        }
        for (int x = 95; x <= 105; ++x) gray_bytes[static_cast<std::size_t>(50) * w + x] = static_cast<char>(40);   // strong anchor
        for (int x = 106; x <= 135; ++x) gray_bytes[static_cast<std::size_t>(50) * w + x] = static_cast<char>(115); // weak connected continuation
        for (int x = 110; x <= 130; ++x) gray_bytes[static_cast<std::size_t>(75) * w + x] = static_cast<char>(115); // isolated weak stroke (no anchor)
        const render::Image src = render::Image::frombytes("L", render::Size{w, h}, gray_bytes);

        const auto run_finish = [](const render::Image& g, int dpi, bool screen, const Json& cfg) {
            return render::screentone::finish_gray(g, render::screentone::Finish::from_dict(cfg), dpi, screen, render::Point{0, 0}, nullptr, nullptr, nullptr);
        };

        // 1a. Hysteresis line tracking preserves connected weak line (y=50) while keeping isolated weak noise (y=75) as tone
        const render::Image no_hyst = run_finish(src, 300, false, Json::object({{"hysteresis", false}}));
        const render::Image with_hyst = run_finish(src, 300, false, Json::object({{"hysteresis", true}}));
        QVERIFY(luma_at(no_hyst, 125, 50) > 100);
        QCOMPARE(static_cast<int>(luma_at(with_hyst, 125, 50)), 0);
        QVERIFY(luma_at(with_hyst, 120, 75) > 100);

        // 1b. Grayscale mode preserves smooth continuous gradation (> 40 distinct shades) + black ink lines
        const render::Image smooth_gray = run_finish(src, 300, true, Json::object({{"mode", "grayscale"}, {"hysteresis", true}}));
        std::set<int> shades;
        for (int x = 0; x < w; ++x) shades.insert(static_cast<int>(luma_at(smooth_gray, x, 15)));
        QVERIFY2(shades.size() > 40, std::to_string(shades.size()).c_str());
        QCOMPARE(static_cast<int>(luma_at(smooth_gray, 100, 50)), 0);

        // 1c. Continuous AM halftone (print mode) is strictly bitonal {0, 255} with monotonically decreasing ink density left -> right
        const render::Image cont_am =
            run_finish(src, 600, true, Json::object({{"mode", "continuous"}, {"screen", "am"}, {"dot_shape", "diamond"}, {"lpi", 60}}));
        std::array<double, 4> band_black{};
        const int band_xs[4][2] = {{25, 60}, {65, 88}, {152, 185}, {190, 225}};
        for (int b = 0; b < 4; ++b) {
            int black_px = 0;
            int count = 0;
            for (int y = 5; y < 25; ++y) {
                for (int x = band_xs[b][0]; x < band_xs[b][1]; ++x) {
                    const int v = luma_at(cont_am, x, y);
                    QVERIFY(v == 0 || v == 255);
                    if (v == 0) ++black_px;
                    ++count;
                }
            }
            band_black[b] = static_cast<double>(black_px) / std::max(1, count);
        }
        QVERIFY(band_black[0] > band_black[1]);
        QVERIFY(band_black[1] > band_black[2]);
        QVERIFY(band_black[2] > band_black[3]);

        // 1d. manga_rich preset produces richer tone steps than default 3-step & guided descreen dampens 2x2 hatching
        const render::Image default_proof = run_finish(src, 300, false, Json::object());
        const render::Image rich_proof = run_finish(src, 300, false, Json::object({{"preset", "manga_rich"}}));
        std::set<int> def_levels, rich_levels;
        for (int x = 0; x < w; ++x) {
            def_levels.insert(static_cast<int>(luma_at(default_proof, x, 10)));
            rich_levels.insert(static_cast<int>(luma_at(rich_proof, x, 10)));
        }
        QVERIFY2(rich_levels.size() > def_levels.size(),
                 ("rich=" + std::to_string(rich_levels.size()) + " def=" + std::to_string(def_levels.size())).c_str());

        // 1e. Silhouette-aware GrabCut clothes_value ("beta") does NOT crush light background sky inside person rect_mm,
        //     and dark bangs inside face rect_mm stay dark ink instead of bleaching white.
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const fs::path root = utf8_path(tmp.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array({"d1.genko", "D1", 1, "a4-mono"}), Json::object({{"autonomy", "review_at_end"}})).ok);
        Json bible = fixture("bible.json");
        bible["characters"][0]["look"]["clothes_value"] = "beta";
        bible["style"]["finish"] = Json::object({{"preset", "manga_rich"}});
        QVERIFY(agent.call("set_bible", Json::array({"d1.genko", bible}), Json{{"commit", true}}).ok);
        QVERIFY(agent.call("set_script", Json::array({"d1.genko", script_for_pages(1)}), Json{{"commit", true}}).ok);
        Json plan = fixture("p001.json");
        QVERIFY(agent.call("submit_name", Json::array({"d1.genko", plan}), Json{{"commit", true}}).ok);

        const Document doc0 = genko::service::load_episode(root / "d1.genko");
        const genko::core::Frame* f2 = nullptr;
        for (const genko::core::Frame* f : doc0.page(0).leaf_frames()) {
            if (f->panel && genko::core::py_get(*f->panel, "slot") == Json("p2")) f2 = f;
        }
        QVERIFY(f2 != nullptr);

        const ToolResult req = agent.call("generation_request", Json::array(), Json{{"project", "d1.genko"}, {"page", 1}, {"frame_id", f2->id}});
        QVERIFY2(req.ok, req.to_dict().dump().c_str());
        const render::Image char_img = synthetic_character_panel(320, 400, 222, 95);
        const std::string inbox_file = write_inbox_png(req.data, "char.png", char_img);
        // Deliberately wide person box [0.10, 0.12, 0.80, 0.82] that includes wide background sky on left/right of torso
        const Json wide_regions = Json::array({
            Json::object({{"kind", "person"}, {"char", "hina"}, {"box01", Json::array({0.10, 0.12, 0.80, 0.82})}}),
            Json::object({{"kind", "face"}, {"char", "hina"}, {"box01", Json::array({0.34, 0.13, 0.32, 0.30})}}),
        });
        const ToolResult taken = agent.call("take_panel_art", Json::array(),
                                            Json{{"project", "d1.genko"},
                                                 {"request_id", req.data["request"]["id"]},
                                                 {"image", Json{{"file", inbox_file}, {"origin", agent_origin()}}},
                                                 {"regions", wide_regions},
                                                 {"upscale", false}});
        QVERIFY2(taken.ok, taken.to_dict().dump().c_str());

        const Document doc1 = genko::service::load_episode(root / "d1.genko");
        render::RenderOptions ro;
        ro.mode = "proof";
        const render::Image rendered = render::render_page(doc1.page(0), 150, ro, &doc1).image;
        const auto px_x = [&](double fx) { return render::mm_to_px(f2->rect.x.value() + f2->rect.width.value() * fx, 150); };
        const auto px_y = [&](double fy) { return render::mm_to_px(f2->rect.y.value() + f2->rect.height.value() * fy, 150); };
        // Torso center -> clothes_value "beta" turns dark grey 95 into pure black (0)
        QCOMPARE(static_cast<int>(luma_at(rendered, px_x(0.50), px_y(0.65))), 0);
        // Background sky at x=0.18 inside the wide person box -> preserved white/light (> 200), NOT crushed to black!
        QVERIFY2(luma_at(rendered, px_x(0.18), px_y(0.65)) > 200,
                 std::to_string(luma_at(rendered, px_x(0.18), px_y(0.65))).c_str());
        // Dark hair bangs in upper head inside face box -> preserved solid ink black (0), NOT washed out!
        QCOMPARE(static_cast<int>(luma_at(rendered, px_x(0.50), px_y(0.20))), 0);
    }

    void domain2And4StyleContinuityNanoBananaAndInpaintLock() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const fs::path root = utf8_path(tmp.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array({"d24.genko", "D24", 1, "commercial-b4"}), Json{{"autonomy", "review_at_end"}}).ok);
        Json bible = fixture("bible.json");
        bible["locations"].push_back(Json::object({{"id", "loc_classroom"}, {"name", "教室"}, {"desc", "放課後の教室"}, {"times", Json::array({"sunset"})}}));
        QVERIFY(agent.call("set_bible", Json::array({"d24.genko", bible}), Json{{"commit", true}}).ok);
        QVERIFY(agent.call("set_script", Json::array({"d24.genko", script_for_pages(1)}), Json{{"commit", true}}).ok);

        // Panel 1: loc_rooftop (hina), Panel 2: cutaway loc_classroom (sora), Panel 3: back to loc_rooftop (hina)
        Json plan = fixture("p001.json");
        plan["panels"][1]["location_id"] = "loc_classroom";
        plan["panels"][1]["characters"] = Json::array({Json{{"id", "sora"}, {"pose", "立つ"}, {"expression", "真剣"}, {"facing", "left"}, {"pos", "center"}, {"scale", 0.8}}});
        QVERIFY(agent.call("submit_name", Json::array({"d24.genko", plan}), Json{{"commit", true}}).ok);

        const Document doc0 = genko::service::load_episode(root / "d24.genko");
        const auto leaves = doc0.page(0).leaf_frames();
        QCOMPARE(leaves.size(), std::size_t{3});
        const std::string f1 = leaves[0]->id;
        const std::string f3 = leaves[2]->id;

        // Place a 3D figure in f1 using declarative panel_place (Domain 6.3) and test google:nano-banana request (Domain 2)
        const ToolResult placed_fig = agent.call(
            "apply_ops", Json::array(),
            Json{{"project", "d24.genko"},
                 {"commit", true},
                 {"ops", Json::array({Json{{"op", "add_figure"},
                                           {"page", 1},
                                           {"id", "fig_hina"},
                                           {"preset", "stand"},
                                           {"panel_place", Json{{"frame_id", f1}, {"shot", "LS"}, {"pos", "right"}, {"facing", "left"}}}}})}});
        QVERIFY2(placed_fig.ok, placed_fig.to_dict().dump().c_str());

        const ToolResult req1 = agent.call("generation_request", Json::array(),
                                           Json{{"project", "d24.genko"}, {"page", 1}, {"frame_id", f1}, {"tool", "google:nano-banana"}});
        QVERIFY2(req1.ok, req1.to_dict().dump().c_str());
        const Json& r1 = req1.data["request"];
        const int sug_w = r1["size"]["suggested_px"][0].get<int>();
        const int sug_h = r1["size"]["suggested_px"][1].get<int>();
        QVERIFY2(static_cast<long long>(sug_w) * sug_h >= 1400000LL, (std::to_string(sug_w) + "x" + std::to_string(sug_h)).c_str());
        // control_3dpose is false for google:nano-banana -> white-paper guides/sketch2d.png instead of black guides/figures.png!
        QVERIFY(req1.data["files"].contains("guides/sketch2d.png"));
        QVERIFY(!req1.data["files"].contains("guides/figures.png"));
        QVERIFY2(r1["files"].contains("image_order"), r1["files"].dump().c_str());
        QCOMPARE(r1["files"]["image_order"][0], Json("guides/sketch2d.png"));
        const render::Image sketch = render::read_png(genko::storage::read_file(utf8_path(req1.data["files"]["guides/sketch2d.png"])));
        QCOMPARE(static_cast<int>(luma_at(sketch, 2, 2)), 255);  // white paper corner

        // Adopt f1 with a square 1024x1024 image and crop01="auto" (f1 is wide top tier -> auto crops vertically!)
        const render::Image square_img = synthetic_character_panel(1024, 1024, 210, 85);
        const std::string f1_inbox = write_inbox_png(req1.data, "p1_sq.png", square_img);
        const ToolResult take1 = agent.call("take_panel_art", Json::array(),
                                            Json{{"project", "d24.genko"},
                                                 {"request_id", r1["id"]},
                                                 {"image", Json{{"file", f1_inbox}, {"origin", agent_origin()}}},
                                                 {"crop01", "auto"},
                                                 {"regions", "auto"},
                                                 {"upscale", false}});
        QVERIFY2(take1.ok, take1.to_dict().dump().c_str());
        QCOMPARE(take1.data["steps"][0]["step"], Json("crop"));

        // Request Panel 3 (loc_rooftop, hina) AFTER cutaway Panel 2 (loc_classroom, sora):
        // Must receive guides/page_context.png AND backward-matched refs/previous_panel.png from Panel 1!
        const ToolResult req3 = agent.call("generation_request", Json::array(),
                                           Json{{"project", "d24.genko"}, {"page", 1}, {"frame_id", f3}, {"tool", "google:nano-banana"}});
        QVERIFY2(req3.ok, req3.to_dict().dump().c_str());
        QVERIFY2(req3.data["files"].contains("guides/page_context.png"), req3.data["files"].dump().c_str());
        QVERIFY2(req3.data["files"].contains("refs/previous_panel.png"), req3.data["files"].dump().c_str());

        // Domain 4: Pixel-locked inpaint on Panel 1 (`regions: ["face:hina"]`)
        const std::string parent_cand = take1.data["candidate_id"].get<std::string>();
        const ToolResult inpaint_req = agent.call("generation_request", Json::array(),
                                                  Json{{"project", "d24.genko"},
                                                       {"page", 1},
                                                       {"frame_id", f1},
                                                       {"mode", "inpaint"},
                                                       {"parent", parent_cand},
                                                       {"regions", Json::array({"face:hina"})},
                                                       {"instruction", "表情を笑顔に変える"}});
        QVERIFY2(inpaint_req.ok, inpaint_req.to_dict().dump().c_str());
        const render::Image src_png = render::read_png(genko::storage::read_file(utf8_path(inpaint_req.data["files"]["source.png"])));
        const render::Image mask_png = render::read_png(genko::storage::read_file(utf8_path(inpaint_req.data["files"]["mask.png"])));
        // Simulate an API generator that drifted/hallucinated across EVERY pixel of the whole image
        std::string drifted(static_cast<std::size_t>(src_png.width()) * src_png.height() * 3, '\0');
        const std::string src_rgb = src_png.convert("RGB").tobytes();
        for (std::size_t i = 0; i < drifted.size(); ++i) {
            drifted[i] = static_cast<char>((static_cast<unsigned char>(src_rgb[i]) + 63) % 251);
        }
        const render::Image mutated = render::Image::frombytes("RGB", src_png.size(), drifted);
        const std::string inp_file = write_inbox_png(inpaint_req.data, "drifted.png", mutated);
        const ToolResult imp = agent.call("import_images", Json::array(),
                                          Json{{"project", "d24.genko"},
                                               {"request_id", inpaint_req.data["request"]["id"]},
                                               {"images", Json::array({Json{{"file", inp_file}, {"origin", agent_origin()}}})}});
        QVERIFY2(imp.ok, imp.to_dict().dump().c_str());
        const std::string new_cid = imp.data["candidates"][0].get<std::string>();
        QCOMPARE(imp.data["metrics"][new_cid]["pixel_locked"], Json(true));

        // Verify bit-for-bit identity outside dilated+feathered mask support (distance > 12 px from mask)
        const Document doc_after = genko::service::load_episode(root / "d24.genko");
        std::string asset_ref;
        for (const Json& c : (*doc_after.page(0).leaf_frames()[0]->panel)["candidates"]) {
            if (c["id"] == Json(new_cid)) asset_ref = c["asset"].get<std::string>();
        }
        QVERIFY(!asset_ref.empty());
        const auto locked_bytes = genko::storage::AssetStore(root / "d24.genko").get_bytes(asset_ref, ".png");
        QVERIFY(locked_bytes.has_value());
        const render::Image locked_img = render::read_png(*locked_bytes).convert("RGB");
        QCOMPARE(locked_img.size(), src_png.size());
        const render::Image mask_l = mask_png.convert("L");
        const std::string mask_b = mask_l.tobytes();
        const std::string locked_b = locked_img.tobytes();
        const int mw = mask_l.width();
        const int mh = mask_l.height();
        int outside_checked = 0;
        int outside_diffs = 0;
        int inside_diffs = 0;
        for (int y = 0; y < mh; ++y) {
            for (int x = 0; x < mw; ++x) {
                bool near_mask = false;
                for (int dy = -12; dy <= 12 && !near_mask; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= mh) continue;
                    for (int dx = -12; dx <= 12; ++dx) {
                        const int nx = x + dx;
                        if (nx >= 0 && nx < mw && static_cast<unsigned char>(mask_b[static_cast<std::size_t>(ny) * mw + nx]) >= 128) {
                            near_mask = true;
                            break;
                        }
                    }
                }
                const std::size_t off = (static_cast<std::size_t>(y) * mw + x) * 3;
                const bool diff = locked_b[off] != src_rgb[off] || locked_b[off + 1] != src_rgb[off + 1] || locked_b[off + 2] != src_rgb[off + 2];
                if (!near_mask) {
                    ++outside_checked;
                    if (diff) ++outside_diffs;
                } else if (static_cast<unsigned char>(mask_b[static_cast<std::size_t>(y) * mw + x]) >= 200 && diff) {
                    ++inside_diffs;
                }
            }
        }
        QVERIFY(outside_checked > 10000);
        QCOMPARE(outside_diffs, 0);
        QVERIFY(inside_diffs > 100);
    }

    void domain3And5BuchinukiCutoutAndHaloFreeUpscale() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const fs::path root = utf8_path(tmp.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array({"d35.genko", "D35", 1, "a4-mono"}), Json{{"autonomy", "review_at_end"}}).ok);
        QVERIFY(agent.call("set_bible", Json::array({"d35.genko", fixture("bible.json")}), Json{{"commit", true}}).ok);
        QVERIFY(agent.call("set_script", Json::array({"d35.genko", script_for_pages(1)}), Json{{"commit", true}}).ok);

        Json plan = fixture("p001.json");
        plan["panels"][0]["overflow"] = true;
        plan["panels"][0]["overflow_pad_mm"] = 14.0;
        QVERIFY2(agent.call("submit_name", Json::array({"d35.genko", plan}), Json{{"commit", true}}).ok, "submit_name overflow_pad_mm");

        const Document doc0 = genko::service::load_episode(root / "d35.genko");
        const genko::core::Frame* f1 = doc0.page(0).leaf_frames()[0];
        const ToolResult req = agent.call("generation_request", Json::array(), Json{{"project", "d35.genko"}, {"page", 1}, {"frame_id", f1->id}});
        QVERIFY2(req.ok, req.to_dict().dump().c_str());
        QCOMPARE(req.data["request"]["size"]["pad_mm"].get<double>(), 14.0);

        // Build an image with white exterior margin and a medium-grey (110) vertical pillar extending all the way to the bottom
        // edge (crossing p1's bottom frame border and the white gutter below p1!).
        const int iw = 320;
        const int ih = 200;
        std::string raw(static_cast<std::size_t>(iw) * ih * 3, static_cast<char>(252));
        for (int y = 20; y < ih; ++y) {
            for (int x = 120; x < 200; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * iw + x) * 3;
                const char v = (x == 120 || x == 199 || y == 20) ? static_cast<char>(20) : static_cast<char>(115);
                raw[idx] = raw[idx + 1] = raw[idx + 2] = v;
            }
        }
        const render::Image breakout_src = render::Image::frombytes("RGB", render::Size{iw, ih}, raw);
        const std::string inbox_file = write_inbox_png(req.data, "breakout.png", breakout_src);
        QVERIFY(agent.call("take_panel_art", Json::array(),
                           Json{{"project", "d35.genko"},
                                {"request_id", req.data["request"]["id"]},
                                {"image", Json{{"file", inbox_file}, {"origin", agent_origin()}}},
                                {"upscale", false}})
                    .ok);

        // Derive foreground cutout (Domain 3.3)
        const ToolResult cut = agent.call("derive", Json::array(),
                                          Json{{"project", "d35.genko"}, {"page", 1}, {"frame_id", f1->id}, {"kind", "cutout"}});
        QVERIFY2(cut.ok, cut.to_dict().dump().c_str());
        QCOMPARE(cut.data["adopt"]["above_frames"], Json(true));
        QCOMPARE(cut.data["adopt"]["clip_to"], Json("none"));

        // Adopt cutout with above_frames=true, clip_to="none" (Domain 3.1)
        const ToolResult adopted_above = agent.call("adopt", Json::array(),
                                                    Json{{"project", "d35.genko"},
                                                         {"candidate_id", cut.data["candidate_id"]},
                                                         {"page", 1},
                                                         {"frame_id", f1->id},
                                                         {"to", "art"},
                                                         {"above_frames", true},
                                                         {"clip_to", "none"},
                                                         {"upscale", false}});
        QVERIFY2(adopted_above.ok, adopted_above.to_dict().dump().c_str());

        // Reload from disk to verify v4 project.json persistence of above_frames
        const Document reloaded = genko::service::load_episode(root / "d35.genko");
        bool saw_above = false;
        for (const genko::core::Layer& l : reloaded.page(0).layers) {
            if (l.kind == genko::core::LayerKind::Placed && l.frame_id == f1->id) {
                saw_above = l.above_frames;
                QCOMPARE(l.clip_to, std::string("none"));
            }
        }
        QVERIFY(saw_above);

        // Verify Z-order on rendered page: at the center of p1's bottom border (x = mid, y = bottom border + 2mm into gutter),
        // the grey breakout pillar paints OVER the black border and white gutter (luma < 240 on gutter, > 40 on border!).
        render::RenderOptions ro;
        ro.mode = "proof";
        const render::Image page_img = render::render_page(reloaded.page(0), 120, ro, &reloaded).image;
        const int mid_x = render::mm_to_px(f1->rect.x.value() + f1->rect.width.value() * 0.5, 120);
        const int border_y = render::mm_to_px(f1->rect.y.value() + f1->rect.height.value(), 120);
        const int gutter_y = render::mm_to_px(f1->rect.y.value() + f1->rect.height.value() + 3.0, 120);
        // Scan across the bottom border band [border_y - 4, border_y + 4]:
        // On left_x (no breakout pillar), the black panel border is visible (min luma < 60);
        // On mid_x (covered by above_frames breakout pillar), the grey pillar paints OVER the black border (min luma > 80)!
        const int left_x = render::mm_to_px(f1->rect.x.value() + 12.0, 120);
        int min_left_border = 255;
        int min_mid_border = 255;
        for (int dy = -4; dy <= 4; ++dy) {
            min_left_border = std::min<int>(min_left_border, luma_at(page_img, left_x, border_y + dy));
            min_mid_border = std::min<int>(min_mid_border, luma_at(page_img, mid_x, border_y + dy));
        }
        QVERIFY2(min_left_border < 60, std::to_string(min_left_border).c_str());
        QVERIFY2(min_mid_border > 80, std::to_string(min_mid_border).c_str());
        // Inside the white gutter below p1: mid_x has the breakout pillar (< 235), while left_x is pure white gutter (255)!
        QCOMPARE(static_cast<int>(luma_at(page_img, left_x, gutter_y)), 255);
        QVERIFY2(luma_at(page_img, mid_x, gutter_y) < 235, std::to_string(luma_at(page_img, mid_x, gutter_y)).c_str());

        // Domain 5: Halo-free manga lineart upscaler (`method: "genko_manga"`)
        const ToolResult up = agent.call("upscale", Json::array(),
                                         Json{{"project", "d35.genko"},
                                              {"page", 1},
                                              {"frame_id", f1->id},
                                              {"scale", 2.0},
                                              {"method", "genko_manga"}});
        QVERIFY2(up.ok, up.to_dict().dump().c_str());
        // Direct check on sharp ink line (25) over mid-tone paper (195): zero overshoot > 195, zero undershoot < 25!
        std::string sharp_raw(80 * 80 * 3, static_cast<char>(195));
        for (int y = 10; y < 70; ++y) {
            for (int x = 38; x <= 41; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * 80 + x) * 3;
                sharp_raw[idx] = sharp_raw[idx + 1] = sharp_raw[idx + 2] = static_cast<char>(25);
            }
        }
        const render::Image low_line = render::Image::frombytes("RGB", render::Size{80, 80}, sharp_raw);
        const std::string f2_id = reloaded.page(0).leaf_frames()[1]->id;
        const ToolResult req2 = agent.call("generation_request", Json::array(), Json{{"project", "d35.genko"}, {"page", 1}, {"frame_id", f2_id}});
        QVERIFY(req2.ok);
        const std::string line_file = write_inbox_png(req2.data, "line.png", low_line);
        const ToolResult imp2 = agent.call("import_images", Json::array(),
                                           Json{{"project", "d35.genko"},
                                                {"request_id", req2.data["request"]["id"]},
                                                {"images", Json::array({Json{{"file", line_file}, {"origin", agent_origin()}}})}});
        QVERIFY(imp2.ok);
        const std::string cid2 = imp2.data["candidates"][0].get<std::string>();
        const ToolResult up2 = agent.call("upscale", Json::array(),
                                          Json{{"project", "d35.genko"},
                                               {"page", 1},
                                               {"frame_id", f2_id},
                                               {"candidate_id", cid2},
                                               {"scale", 2.0},
                                               {"method", "genko_manga"}});
        QVERIFY2(up2.ok, up2.to_dict().dump().c_str());
        const Document after_up = genko::service::load_episode(root / "d35.genko");
        std::string up_asset;
        for (const Json& c : (*after_up.page(0).leaf_frames()[1]->panel)["candidates"]) {
            if (c["id"] == up2.data["candidate_id"]) up_asset = c["asset"].get<std::string>();
        }
        const auto up_bytes = genko::storage::AssetStore(root / "d35.genko").get_bytes(up_asset, ".png");
        QVERIFY(up_bytes.has_value());
        const render::Image up_img = render::read_png(*up_bytes).convert("L");
        QCOMPARE(up_img.size(), (render::Size{160, 160}));
        for (unsigned char px : up_img.tobytes()) {
            QVERIFY2(px <= 195, ("white halo overshoot: " + std::to_string(px)).c_str());
            QVERIFY2(px >= 25, ("dark ringing undershoot: " + std::to_string(px)).c_str());
        }
    }

    void domain6And7GridAutoRegionsRoughAndLettering() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const fs::path root = utf8_path(tmp.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array({"d67.genko", "D67", 1, "commercial-b4"}), Json{{"autonomy", "review_at_end"}}).ok);

        // Domain 7: bible with allow_border_overlap, G-pen swell/taper on speech balloons, and kanji-less font horror_chokoku on thought
        Json bible = fixture("bible.json");
        bible["style"]["allow_border_overlap"] = true;
        bible["lettering"] = Json::object({
            {"speech", Json::object({{"pen_swell", 0.42}, {"pen_taper", 0.50}, {"pen_strokes", 2}, {"pen_angle", 45.0}})},
            {"thought", Json::object({{"font", "horror_chokoku"}})},
        });
        const ToolResult sb = agent.call("set_bible", Json::array({"d67.genko", bible}), Json{{"commit", true}});
        QVERIFY2(sb.ok, sb.to_dict().dump().c_str());
        QVERIFY(agent.call("set_script", Json::array({"d67.genko", script_for_pages(1)}), Json{{"commit", true}}).ok);

        // Domain 6.3 + 7.4: submit_name with auto_rough=true -> traces pencil rough onto name layer AND emits font_kanji_fallback warning
        Json plan = fixture("p001.json");
        plan["allow_border_overlap"] = true;
        plan["panels"][0]["fx"] = Json::array({"雨", "汗"});
        const ToolResult sn = agent.call("submit_name", Json::array({"d67.genko", plan}), Json{{"commit", true}, {"auto_rough", true}});
        QVERIFY2(sn.ok, sn.to_dict().dump().c_str());
        QCOMPARE(sn.data["auto_rough"], Json(true));
        bool saw_kanji_warn = false;
        for (const auto& iss : sn.issues) {
            if (iss.code == "font_kanji_fallback") saw_kanji_warn = true;
        }
        QVERIFY2(saw_kanji_warn, sn.to_dict().dump().c_str());

        const Document doc = genko::service::load_episode(root / "d67.genko");
        // Verify auto_rough placed 3D figures (for automatic pose/sketch2d guides) AND traced pencil strokes onto the name layer
        QCOMPARE(doc.page(0).prims.size(), std::size_t{3});
        int pencil_strokes = 0;
        for (const genko::core::Layer& l : doc.page(0).layers) {
            if (l.role == genko::core::LayerRole::Name && l.strokes) pencil_strokes += static_cast<int>(l.strokes->items.size());
        }
        QVERIFY2(pencil_strokes > 10, std::to_string(pencil_strokes).c_str());

        // Add a speech line to verify G-pen pen_swell/pen_taper propagated from bible.lettering
        Json script2 = script_for_pages(1);
        script2["scenes"][0]["beats"][2]["kind"] = "dialogue";
        script2["scenes"][0]["beats"][2]["speaker_id"] = "hina";
        QVERIFY(agent.call("set_script", Json::array({"d67.genko", script2}), Json{{"commit", true}}).ok);
        plan["panels"][2]["lines"][0]["balloon"] = "speech";
        QVERIFY(agent.call("submit_name", Json::array({"d67.genko", plan}), Json{{"commit", true}, {"replace", true}}).ok);
        const Document doc_pen = genko::service::load_episode(root / "d67.genko");
        bool saw_pen_swell = false;
        for (const genko::core::StoryLine* line : doc_pen.story_for_page(Num(1))) {
            if (line->balloon == "speech") {
                saw_pen_swell = genko::core::py_get(line->style, "pen_swell") == Json(0.42) &&
                                genko::core::py_get(line->style, "pen_taper") == Json(0.50);
            }
        }
        QVERIFY(saw_pen_swell);

        // Domain 6.1 & 6.2: adopt art, render grid01, report_regions="auto", and finish_page(skip_art_fx=true)
        const std::string f1_id = doc_pen.page(0).leaf_frames()[0]->id;
        const ToolResult req = agent.call("generation_request", Json::array(), Json{{"project", "d67.genko"}, {"page", 1}, {"frame_id", f1_id}});
        QVERIFY(req.ok);
        const std::string f1_file = write_inbox_png(req.data, "p1.png", synthetic_character_panel(400, 260));
        const ToolResult taken = agent.call("take_panel_art", Json::array(),
                                            Json{{"project", "d67.genko"},
                                                 {"request_id", req.data["request"]["id"]},
                                                 {"image", Json{{"file", f1_file}, {"origin", agent_origin()}}},
                                                 {"regions", "auto"},
                                                 {"upscale", false}});
        QVERIFY2(taken.ok, taken.to_dict().dump().c_str());

        const ToolResult grid = agent.call("render", Json::array(),
                                           Json{{"project", "d67.genko"}, {"page", 1}, {"frame_id", f1_id}, {"kind", "grid01"}});
        QVERIFY2(grid.ok && !grid.images.empty(), grid.to_dict().dump().c_str());
        const render::Image grid_img = render::read_png(grid.images[0]);
        QVERIFY(grid_img.width() > 50 && grid_img.height() > 50);

        // finish_page with skip_art_fx=true skips adding rain/sweat layers over adopted AI art
        const ToolResult fin_skip = agent.call("finish_page", Json::array(),
                                               Json{{"project", "d67.genko"}, {"page", 1}, {"commit", false}, {"skip_art_fx", true}});
        QVERIFY2(fin_skip.ok, fin_skip.to_dict().dump().c_str());
        for (const Json& ch : fin_skip.data["changes"]) {
            if (genko::core::py_get(ch, "frame_id") == Json(f1_id)) {
                QVERIFY(ch["kind"] != Json("rain") && ch["kind"] != Json("mark"));
            }
        }
    }

    void domain8AutonomousReviewAtEndAndBatchPageTools() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const fs::path root = utf8_path(tmp.path());
        StudioService agent(root, "ai:antigravity");

        // 1. Create 2-page project in review_at_end mode
        const ToolResult created =
            agent.call("create_project", Json::array({"auto.genko", "自律制作", 2, "a4-mono"}), Json{{"autonomy", "review_at_end"}});
        QVERIFY2(created.ok, created.to_dict().dump().c_str());
        QCOMPARE(created.data["autonomy"], Json("review_at_end"));

        // 2. Set bible & 2-page script
        QVERIFY(agent.call("set_bible", Json::array({"auto.genko", fixture("bible.json")}), Json{{"commit", true}}).ok);
        QVERIFY2(agent.call("set_script", Json::array({"auto.genko", script_for_pages(2)}), Json{{"commit", true}}).ok, "set_script 2p");

        // 3. Import character sheets with face_box01 (NO human approval!)
        for (const char* cid : {"hina", "sora"}) {
            const ToolResult sreq = agent.call("generation_request", Json::array(), Json{{"project", "auto.genko"}, {"character_id", cid}});
            QVERIFY2(sreq.ok, sreq.to_dict().dump().c_str());
            const std::string sfile = write_inbox_png(sreq.data, std::string(cid) + ".png", synthetic_character_panel(512, 512));
            const ToolResult simp = agent.call(
                "import_images", Json::array(),
                Json{{"project", "auto.genko"},
                     {"request_id", sreq.data["request"]["id"]},
                     {"images", Json::array({Json{{"file", sfile}, {"face_box01", Json::array({0.25, 0.10, 0.50, 0.45})}, {"origin", agent_origin()}}})}});
            QVERIFY2(simp.ok, simp.to_dict().dump().c_str());
        }

        // 4. Plan & self-review both Page 1 and Page 2 without stopping for human name_ok
        for (int p : {1, 2}) {
            const Json pplan = fixture(p == 1 ? "p001.json" : "p002.json");
            const ToolResult sn = agent.call("submit_name", Json::array({"auto.genko", pplan}), Json{{"commit", true}, {"auto_rough", true}});
            QVERIFY2(sn.ok, sn.to_dict().dump().c_str());
            const ToolResult rv = agent.call("record_review", Json::array({"auto.genko", p, 0.9, "構成よし"}), Json::object());
            QVERIFY2(rv.ok, rv.to_dict().dump().c_str());
        }

        // Verify next_actions goes straight to gen_panel for BOTH page 1 and page 2 (no await_human:name, no await_human:sheet, no pilot:1 blocker!)
        const ToolResult nxt = agent.call("next", Json::array({"auto.genko", 20}), Json::object());
        QVERIFY2(nxt.ok, nxt.to_dict().dump().c_str());
        bool saw_p1_gen = false;
        bool saw_p2_gen = false;
        for (const Json& it : nxt.data["items"]) {
            QVERIFY2(it["kind"] != Json("await_human"), it.dump().c_str());
            QVERIFY2(it["blocked_by"].empty(), it.dump().c_str());
            if (it["kind"] == Json("gen_panel") && it["target"]["page"] == Json(1)) saw_p1_gen = true;
            if (it["kind"] == Json("gen_panel") && it["target"]["page"] == Json(2)) saw_p2_gen = true;
        }
        QVERIFY(saw_p1_gen && saw_p2_gen);

        // 5. Batch page_requests + take_page_art(finish=true) for Page 1 and Page 2!
        for (int p : {1, 2}) {
            const ToolResult batch_req =
                agent.call("page_requests", Json::array(), Json{{"project", "auto.genko"}, {"page", p}, {"tool", "google:nano-banana"}});
            QVERIFY2(batch_req.ok, batch_req.to_dict().dump().c_str());
            QVERIFY(batch_req.data["count"].get<int>() >= 3);
            // Verify unapproved character sheet + face_box01 crop was automatically attached to panel references!
            if (p == 1) {
                const Json& files0 = batch_req.data["requests"][0]["files"];
                QVERIFY2(files0.contains("refs/hina_sheet.png"), files0.dump().c_str());
                QVERIFY2(files0.contains("refs/hina_face.png"), files0.dump().c_str());
            }
            Json panel_inputs = Json::array();
            for (const Json& entry : batch_req.data["requests"]) {
                const std::string pfile = write_inbox_png(entry, "art.png", synthetic_character_panel(1024, 1024));
                panel_inputs.push_back(Json::object({
                    {"request_id", entry["request_id"]},
                    {"image", Json::object({{"file", pfile}, {"origin", agent_origin()}})},
                    {"crop01", "auto"},
                    {"regions", "auto"},
                }));
            }
            const ToolResult batch_take = agent.call("take_page_art", Json::array(),
                                                     Json{{"project", "auto.genko"},
                                                          {"page", p},
                                                          {"panels", panel_inputs},
                                                          {"upscale", true},
                                                          {"method", "genko_manga"},
                                                          {"finish", true},
                                                          {"move_misread", true},
                                                          {"skip_art_fx", true}});
            QVERIFY2(batch_take.ok, batch_take.to_dict().dump().c_str());
            QCOMPARE(batch_take.data["finished"], Json(true));
        }

        // 6. Now all pages are stage=="finish": next has zero remaining agent items, waiting_for holds the consolidated
        //    final human review/export gate ("export"), and evaluate::audit confirms ZERO audit violations!
        const ToolResult final_next = agent.call("next", Json::array({"auto.genko", 10}), Json::object());
        QVERIFY2(final_next.ok, final_next.to_dict().dump().c_str());
        QVERIFY2(final_next.data["items"].empty(), final_next.data.dump().c_str());
        QCOMPARE(final_next.data["waiting_for"], Json::array({Json::object({{"gate", "export"}})}));

        const Json audit_report = genko::service::evaluate::audit(root / "auto.genko");
        QVERIFY2(audit_report.value("ok", false), audit_report.dump().c_str());
        QVERIFY(audit_report["violations"].empty());

        // 7. Core single-panel non-destructive guarantee: replacing ONLY panel 2 on Page 1 leaves all sibling panels on
        //    Page 1 and all panels on Page 2 with their exact asset SHA-256 untouched!
        const auto snapshot_assets = [&]() {
            const Document d = genko::service::load_episode(root / "auto.genko");
            std::map<std::string, std::string> m;
            for (const auto& pg : d.pages) {
                for (const genko::core::Layer& l : pg->layers) {
                    if (l.kind == genko::core::LayerKind::Placed && l.frame_id && l.asset) {
                        m[pg->index.repr() + ":" + *l.frame_id] = *l.asset;
                    }
                }
            }
            return m;
        };
        const auto before_assets = snapshot_assets();
        QVERIFY(before_assets.size() >= 6);
        const Document d_now = genko::service::load_episode(root / "auto.genko");
        const std::string replace_fid = d_now.page(0).leaf_frames()[1]->id;
        const ToolResult rep_req =
            agent.call("generation_request", Json::array(), Json{{"project", "auto.genko"}, {"page", 1}, {"frame_id", replace_fid}});
        QVERIFY(rep_req.ok);
        const std::string rep_file = write_inbox_png(rep_req.data, "replaced_only_one.png", synthetic_character_panel(700, 700, 198, 70));
        const ToolResult rep_take = agent.call("take_panel_art", Json::array(),
                                               Json{{"project", "auto.genko"},
                                                    {"request_id", rep_req.data["request"]["id"]},
                                                    {"image", Json{{"file", rep_file}, {"origin", agent_origin()}}},
                                                    {"regions", "auto"},
                                                    {"method", "genko_manga"}});
        QVERIFY2(rep_take.ok, rep_take.to_dict().dump().c_str());

        const auto after_assets = snapshot_assets();
        QCOMPARE(after_assets.size(), before_assets.size());
        for (const auto& [key, old_sha] : before_assets) {
            if (key == "1:" + replace_fid) {
                QVERIFY2(after_assets.at(key) != old_sha, "target panel asset updated");
            } else {
                QCOMPARE(after_assets.at(key), old_sha);
            }
        }
    }

    void postRunRefinements1To7() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const fs::path root = utf8_path(tmp.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array({"ref17.genko", "Ref17", 1, "commercial-b4"}), Json{{"autonomy", "review_at_end"}}).ok);

        Json bible = fixture("bible.json");
        bible["characters"][0]["look"]["clothes_value"] = "beta";
        bible["style"]["finish"] = Json::object({{"preset", "manga_rich"}});
        QVERIFY(agent.call("set_bible", Json::array({"ref17.genko", bible}), Json{{"commit", true}}).ok);

        Json script = script_for_pages(1);
        script["scenes"][0]["beats"].push_back(
            Json::object({{"id", "b_sfx"}, {"kind", "sfx"}, {"speaker_id", nullptr}, {"text", "ドン！"}, {"emotion", "衝撃"}, {"page", 1}, {"reveal", false}}));
        QVERIFY(agent.call("set_script", Json::array({"ref17.genko", script}), Json{{"commit", true}}).ok);

        // Item 2, 4, 5: submit_name(auto_rough=true) then submit_name(replace=true, auto_rough=true) with expressive SFX & breakout_edges
        Json plan = fixture("p001.json");
        QVERIFY2(agent.call("submit_name", Json::array({"ref17.genko", plan}), Json{{"commit", true}, {"auto_rough", true}}).ok, "first auto_rough");
        const std::size_t first_prim_count = genko::service::load_episode(root / "ref17.genko").page(0).prims.size();
        QVERIFY(first_prim_count >= 1);

        plan["tiers"][0]["h"] = 0.23;
        plan["tiers"][1]["h"] = 0.77;
        plan["tiers"][0]["tilt_mm"] = -6.0;  // slanted Sutherland-Hodgman polygon border to test inward-normal edge classification!
        plan["panels"][0]["overflow"] = true;
        plan["panels"][0]["overflow_pad_mm"] = 14.0;
        plan["panels"][0]["breakout_edges"] = Json::array({"top"});
        plan["panels"][0]["sfx_at"] = Json::array({0.86, 0.16});
        plan["panels"][0]["lines"].push_back(Json::object({{"beat_id", "b_sfx"},
                                                           {"balloon", "sfx"},
                                                           {"breaks", Json::array({"ドン！"})},
                                                           {"rotate_deg", -14.0},
                                                           {"arc", 0.24},
                                                           {"scale", 1.25},
                                                           {"outline_mm", 1.2}}));
        const ToolResult resub =
            agent.call("submit_name", Json::array({"ref17.genko", plan}), Json{{"commit", true}, {"replace", true}, {"auto_rough", true}});
        QVERIFY2(resub.ok, resub.to_dict().dump().c_str());

        // Item 2a: replace=true must NOT stack duplicate/orphaned ar_* 3D prims!
        const Document doc_resub = genko::service::load_episode(root / "ref17.genko");
        QCOMPARE(doc_resub.page(0).prims.size(), first_prim_count);
        std::set<std::string> leaf_ids;
        for (const genko::core::Frame* lf : doc_resub.page(0).leaf_frames()) leaf_ids.insert(lf->id);
        for (const Json& prim : doc_resub.page(0).prims) {
            QVERIFY2(leaf_ids.count(prim["frame_id"].get<std::string>()) == 1, prim.dump().c_str());
        }

        // Item 4a: Expressive SFX styling (rotate_deg, arc, scale -> size_mm, outline_mm + automatic white outline_rgb)
        bool found_sfx = false;
        std::string sfx_line_id;
        std::string p1_dialogue_id;
        const std::string f1_id = doc_resub.page(0).leaf_frames()[0]->id;
        for (const genko::core::StoryLine& sl : doc_resub.story) {
            if (sl.frame_id && *sl.frame_id == f1_id) {
                if (sl.balloon == "sfx") {
                    found_sfx = true;
                    sfx_line_id = sl.id;
                    QCOMPARE(sl.style["rotate_deg"].get<double>(), -14.0);
                    QCOMPARE(sl.style["arc"].get<double>(), 0.24);
                    QCOMPARE(sl.style["size_mm"].get<double>(), 15.0);
                    QCOMPARE(sl.style["outline_mm"].get<double>(), 1.2);
                    QCOMPARE(sl.style["outline_rgb"], Json::array({255, 255, 255}));
                } else if (p1_dialogue_id.empty()) {
                    p1_dialogue_id = sl.id;
                }
            }
        }
        QVERIFY(found_sfx);

        // Item 6 & Item 7b: generation_request(tool="google:nano-banana") on wide p1 includes crop-safe FRAMING MARGIN in prompt
        // AND preserves the pack's `files` (and `pack_files`) dictionary in `to_dict()`!
        const ToolResult req1 =
            agent.call("generation_request", Json::array(), Json{{"project", "ref17.genko"}, {"page", 1}, {"frame_id", f1_id}, {"tool", "google:nano-banana"}});
        QVERIFY2(req1.ok, req1.to_dict().dump().c_str());
        const Json req1_dict = req1.to_dict();
        QVERIFY2(req1_dict["files"].is_object(), req1_dict["files"].dump().c_str());
        QVERIFY(req1_dict["files"].contains("guides/composition.png"));
        QVERIFY(req1_dict["pack_files"].is_object());
        if (req1.data["request"]["size"].contains("suggested_crop01")) {
            const std::string p_ja = req1.data["request"]["prompt"]["ja"].get<std::string>();
            const std::string p_en = req1.data["request"]["prompt"]["en"].get<std::string>();
            QVERIFY2(p_ja.find("構図の余白指定") != std::string::npos, p_ja.c_str());
            QVERIFY2(p_en.find("FRAMING MARGIN:") != std::string::npos, p_en.c_str());
        }

        // Item 7a: `genko studio call` CLI accepts a >1600-byte inline JSON literal without [Errno 36] File name too long!
        const std::string padding(1600, ' ');
        const QString huge_inline_json = QString::fromStdString("{\"target\": \"page\", \"page\": 1" + padding + "}");
        const auto cli_res =
            genko::test::run_genko({"studio", "call", QString::fromStdString((root / "ref17.genko").string()), "inspect", huge_inline_json});
        QVERIFY2(cli_res.exit_code == 0, cli_res.out.constData());
        const Json cli_json = genko::core::parse_python_json(cli_res.out.toStdString());
        QCOMPARE(cli_json["ok"], Json(true));

        // Item 5: derive(kind="cutout") inherits breakout_edges=["top"]:
        // - keeps connected top overflow subject (with soft pad-edge taper at y=0),
        // - clips bottom overflow cleanly at panel border (alpha==0),
        // - prunes disconnected background noise island in top-left gutter (alpha==0)!
        const int iw = 360;
        const int ih = 220;
        std::string raw(static_cast<std::size_t>(iw) * ih * 3, static_cast<char>(250));
        for (int y = 0; y < ih; ++y) {
            for (int x = iw / 2 - 22; x <= iw / 2 + 22; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * iw + x) * 3;
                const char v = (x == iw / 2 - 22 || x == iw / 2 + 22) ? static_cast<char>(12) : static_cast<char>(88);
                raw[idx] = raw[idx + 1] = raw[idx + 2] = v;
            }
        }
        // Add a disconnected dark background noise island in the top-left exterior gutter (y=8..18, x=14..26)
        for (int y = 8; y <= 18; ++y) {
            for (int x = 14; x <= 26; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * iw + x) * 3;
                raw[idx] = raw[idx + 1] = raw[idx + 2] = static_cast<char>(25);
            }
        }
        const render::Image breakout_src = render::Image::frombytes("RGB", render::Size{iw, ih}, raw);
        const std::string inbox_f1 = write_inbox_png(req1.data, "breakout_top.png", breakout_src);
        const ToolResult imp1 = agent.call("import_images", Json::array(),
                                           Json{{"project", "ref17.genko"},
                                                {"request_id", req1.data["request"]["id"]},
                                                {"images", Json::array({Json{{"file", inbox_f1}, {"origin", agent_origin()}}})}});
        QVERIFY2(imp1.ok, imp1.to_dict().dump().c_str());
        const std::string raw_cid = imp1.data["candidates"][0].get<std::string>();

        const ToolResult cut = agent.call("derive", Json::array(),
                                          Json{{"project", "ref17.genko"},
                                               {"page", 1},
                                               {"frame_id", f1_id},
                                               {"candidate_id", raw_cid},
                                               {"kind", "cutout"},
                                               {"params", Json{{"box01", Json::array({0.02, 0.0, 0.90, 1.0})}}}});
        QVERIFY2(cut.ok, cut.to_dict().dump().c_str());
        QCOMPARE(cut.data["breakout_edges"], Json::array({"top"}));
        const std::string cut_cid = cut.data["candidate_id"].get<std::string>();
        {
            const Document d_cut = genko::service::load_episode(root / "ref17.genko");
            std::string cut_asset;
            for (const Json& c : (*d_cut.page(0).leaf_frames()[0]->panel)["candidates"]) {
                if (c["id"] == Json(cut_cid)) cut_asset = c["asset"].get<std::string>();
            }
            const auto cut_bytes = genko::storage::AssetStore(root / "ref17.genko").get_bytes(cut_asset, ".png");
            QVERIFY(cut_bytes.has_value());
            const render::Image cut_rgba = render::read_png(*cut_bytes).convert("RGBA");
            // Top overflow connected pillar (y=12) -> opaque!
            QVERIFY2(cut_rgba.getpixel(iw / 2, 12)[3] > 200.0, std::to_string(cut_rgba.getpixel(iw / 2, 12)[3]).c_str());
            // Outer top pad edge (y=0) -> smoothly feathered rather than razor-hard 255!
            QVERIFY2(cut_rgba.getpixel(iw / 2, 0)[3] < 64.0, std::to_string(cut_rgba.getpixel(iw / 2, 0)[3]).c_str());
            // Bottom overflow (y=ih-6) -> clipped cleanly to transparent because "bottom" is not in breakout_edges!
            QCOMPARE(cut_rgba.getpixel(iw / 2, ih - 6)[3], 0.0);
            // Disconnected top-left gutter noise island (x=20, y=12) -> pruned to transparent!
            QCOMPARE(cut_rgba.getpixel(20, 12)[3], 0.0);
        }

        // Item 1: GrabCut fallback / horizontal railing protection on clothes_value="beta"
        std::string f2_id;
        for (const genko::core::Frame* lf : doc_resub.page(0).leaf_frames()) {
            if (lf->panel && genko::core::py_get(*lf->panel, "slot") == Json("p2")) f2_id = lf->id;
        }
        QVERIFY(!f2_id.empty());
        const ToolResult req2 = agent.call("generation_request", Json::array(), Json{{"project", "ref17.genko"}, {"page", 1}, {"frame_id", f2_id}});
        QVERIFY(req2.ok);
        render::Image rail_panel = synthetic_character_panel(320, 440, 224, 72);
        {
            // Draw a 2px dark horizontal railing all the way across the bright background
            render::Draw dr(rail_panel);
            dr.rectangle(render::BoxF{0, 280, 319, 281}, render::Ink{25, 25, 25});
        }
        const std::string inbox_f2 = write_inbox_png(req2.data, "rail.png", rail_panel);
        const ToolResult take2 = agent.call("take_panel_art", Json::array(),
                                            Json{{"project", "ref17.genko"},
                                                 {"request_id", req2.data["request"]["id"]},
                                                 {"image", Json{{"file", inbox_f2}, {"origin", agent_origin()}}},
                                                 {"regions", "auto"},
                                                 {"upscale", false}});
        QVERIFY2(take2.ok, take2.to_dict().dump().c_str());
        // Even if we explicitly report a huge full-width person box covering bright sky (forcing background inside seed!),
        // clothes_value="beta" must NOT turn the bright sky beside the character into a black vertical bar!
        QVERIFY(agent
                    .call("report_regions", Json::array(),
                          Json{{"project", "ref17.genko"},
                               {"page", 1},
                               {"frame_id", f2_id},
                               {"regions", Json::array({Json{{"kind", "person"}, {"char", "hina"}, {"box01", Json::array({0.05, 0.25, 0.90, 0.70})}},
                                                        Json{{"kind", "face"}, {"char", "hina"}, {"box01", Json::array({0.38, 0.14, 0.24, 0.26})}}})}})
                    .ok);
        {
            const Document d_beta = genko::service::load_episode(root / "ref17.genko");
            const genko::core::Frame* f2_ptr = d_beta.page(0).find_frame(f2_id);
            QVERIFY(f2_ptr != nullptr);
            render::RenderOptions ro;
            ro.mode = "proof";
            const render::Image page_img = render::render_page(d_beta.page(0), 150, ro, &d_beta).image;
            const auto px_x = [&](double fx) { return render::mm_to_px(f2_ptr->rect.x.value() + f2_ptr->rect.width.value() * fx, 150); };
            const auto px_y = [&](double fy) { return render::mm_to_px(f2_ptr->rect.y.value() + f2_ptr->rect.height.value() * fy, 150); };
            // Sky inside the wide person box (x=18%, y=55%) must remain bright (>180), NOT solid black (0)!
            const int sky_luma = luma_at(page_img, px_x(0.18), px_y(0.55));
            const int torso_luma = luma_at(page_img, px_x(0.50), px_y(0.65));
            QVERIFY2(sky_luma > 180, ("sky_luma=" + std::to_string(sky_luma)).c_str());
            QCOMPARE(torso_luma, 0);
        }

        // Adopt f1 as well, verify Item 3 (clamped natural tail on wide f1) & Item 4b (SFX face-overlap auto-relocation)
        // & Item 2b (finish_page deletes ar_* prims of adopted panels)
        QVERIFY(agent
                    .call("adopt", Json::array(),
                          Json{{"project", "ref17.genko"},
                               {"page", 1},
                               {"frame_id", f1_id},
                               {"candidate_id", cut_cid},
                               {"to", "art"},
                               {"above_frames", true},
                               {"clip_to", "none"},
                               {"upscale", false}})
                    .ok);
        // Place Hina's reported face right under the SFX in f1 (and move the dialogue balloon to the far left of wide f1)
        const Document d_pre_fin = genko::service::load_episode(root / "ref17.genko");
        const genko::core::Frame* f1_ptr = d_pre_fin.page(0).find_frame(f1_id);
        QVERIFY(f1_ptr != nullptr);
        const genko::core::StoryLine* sfx_ptr = nullptr;
        for (const genko::core::StoryLine& sl : d_pre_fin.story) {
            if (sl.id == sfx_line_id) sfx_ptr = &sl;
        }
        QVERIFY(sfx_ptr != nullptr);
        const double fx01 = std::clamp((sfx_ptr->x_mm.value() - f1_ptr->rect.x.value()) / f1_ptr->rect.width.value(), 0.05, 0.80);
        const double fy01 = std::clamp((sfx_ptr->y_mm.value() - f1_ptr->rect.y.value()) / f1_ptr->rect.height.value(), 0.05, 0.65);
        QVERIFY(agent
                    .call("apply_ops", Json::array(),
                          Json{{"project", "ref17.genko"},
                               {"commit", true},
                               {"ops", Json::array({Json{{"op", "move_line"},
                                                         {"id", p1_dialogue_id},
                                                         {"x_mm", f1_ptr->rect.x.value() + 4.0},
                                                         {"y_mm", f1_ptr->rect.y.value() + f1_ptr->rect.height.value() - 36.0}}})}})
                    .ok);
        QVERIFY(agent
                    .call("report_regions", Json::array(),
                          Json{{"project", "ref17.genko"},
                               {"page", 1},
                               {"frame_id", f1_id},
                               {"regions", Json::array({Json{{"kind", "face"}, {"char", "hina"}, {"box01", Json::array({fx01, fy01, 0.16, 0.34})}},
                                                        Json{{"kind", "person"}, {"char", "hina"}, {"box01", Json::array({fx01, fy01, 0.22, 0.70})}}})}})
                    .ok);

        const ToolResult fin =
            agent.call("finish_page", Json::array(), Json{{"project", "ref17.genko"}, {"page", 1}, {"commit", true}, {"skip_art_fx", true}});
        QVERIFY2(fin.ok, fin.to_dict().dump().c_str());
        QVERIFY(fin.data.contains("changes") && fin.data["changes"].is_array());
        for (const Json& note : fin.data["changes"]) {
            if (note.is_object() && genko::core::py_str(genko::core::py_get(note, "frame_id")) == f1_id) {
                QVERIFY2(genko::core::py_str(genko::core::py_get(note, "kind")) != "face_covered", fin.data["changes"].dump().c_str());
            }
        }
        const Document d_post_fin = genko::service::load_episode(root / "ref17.genko");
        // Adopted panels f1 & f2 must have had their temporary ar_* prims deleted by finish_page!
        for (const Json& prim : genko::core::iterate(d_post_fin.page(0).prims)) {
            const std::string pfid = genko::core::py_str(genko::core::py_get(prim, "frame_id"));
            QVERIFY2(pfid != f1_id && pfid != f2_id, prim.dump().c_str());
        }
        // Dialogue balloon on far left of wide f1 aiming toward Hina on far right must have a clamped commercial tail (<= 11.5 mm past box edge)!
        for (const genko::core::StoryLine& sl : d_post_fin.story) {
            if (sl.id == p1_dialogue_id && sl.tail.has_value()) {
                const double bx0 = sl.x_mm.value(), by0 = sl.y_mm.value(), bx1 = bx0 + sl.w_mm.value(), by1 = by0 + sl.h_mm.value();
                const double dx_out = std::max({0.0, bx0 - sl.tail->x.value(), sl.tail->x.value() - bx1});
                const double dy_out = std::max({0.0, by0 - sl.tail->y.value(), sl.tail->y.value() - by1});
                const double past_box = std::hypot(dx_out, dy_out);
                QVERIFY2(past_box >= 2.0 && past_box <= 11.5, ("past_box=" + std::to_string(past_box)).c_str());
            }
        }
    }
};

QTEST_GUILESS_MAIN(TestRemediationDomains)
#include "test_remediation_domains.moc"
