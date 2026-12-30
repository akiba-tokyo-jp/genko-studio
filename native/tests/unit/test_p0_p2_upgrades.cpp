// End-to-end unit & integration verification for the P0–P2 Manga Quality & Workflow Upgrade:
// - P0-A: Pre-press checks (balloon_covers_face, text_orphan_wrap, balloon_text_overflow, inward_tail_hits_text,
//         tail_hits_face), add_line / edit_line / move_line `auto_fit: true`, and solo-character speech tail preservation.
// - P0-B: Bleed panel `trim_safe` fitting (preventing outer props/heads from being cut off outside trim_rect_mm)
//         and style catalog URL `?model=` query preservation across HTTP fetch, saved source, and newer().
// - P1:   name_plan@1 schema unlock (none / flash / symbol shapes, explicit group, ruby_runs, emphasis_runs,
//         style_runs, fill_tone, diamond_breaks, auto_tcy, pinned), finish_page pinned protection, single-page subset
//         export, and SNS reading-order auto-pair spread export (right-to-left for right-bound manga).
// - P2:   Spatial location anchors (`spatial` + `camera_facing` viewer-relative wall & desk orientation prompts),
//         character visual distinction checks (`character_visual_similarity` in lint_bible + `sheet_visually_similar`
//         in preflight), `props_state` count/state continuity tracking, `camera_monotony` lint, and organic hand-pen /
//         70s maru-pen panel borders (`hand_pen`, `maru_pen`).

#include <QtTest>

#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "core/balloon_tails.hpp"
#include "core/command_bus.hpp"
#include "core/fukidashi.hpp"
#include "core/json.hpp"
#include "core/model.hpp"
#include "core/paths.hpp"
#include "core/pyconv.hpp"
#include "core/pyops.hpp"
#include "formats/checks.hpp"
#include "formats/export.hpp"
#include "formats/pillow_save.hpp"
#include "render/draw.hpp"
#include "render/image.hpp"
#include "render/ops_registry.hpp"
#include "render/page.hpp"
#include "render/png.hpp"
#include "render/text/lettering.hpp"
#include "service/book.hpp"
#include "service/human_service.hpp"
#include "service/layout.hpp"
#include "service/letter.hpp"
#include "service/lint.hpp"
#include "service/stylecat.hpp"
#include "service/studio_service.hpp"
#include "service/text.hpp"
#include "storage/asset_store.hpp"
#include "storage/fsutil.hpp"
#include "studio/schemas.hpp"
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

struct ScopedEnv {
    QByteArray name;
    QByteArray prev;
    bool had = false;
    ScopedEnv(const char* key, const std::string& val) : name(key) {
        had = qEnvironmentVariableIsSet(key);
        if (had) prev = qgetenv(key);
        qputenv(key, QByteArray::fromStdString(val));
    }
    ~ScopedEnv() {
        if (had) {
            qputenv(name.constData(), prev);
        } else {
            qunsetenv(name.constData());
        }
    }
};

const Json kAgentOrigin = Json::object({{"kind", "agent"}, {"tool_id", "google:nano-banana"}, {"model", "gemini-nano-banana-3"}});

std::string png_of(const render::Image& img) {
    genko::formats::PngSave save;
    save.optimize = false;
    return genko::formats::png_bytes(img, save);
}

bool has_issue_code(const Json& issues, const std::string& code) {
    for (const Json& item : genko::core::iterate(issues)) {
        if (item.is_object() && genko::core::py_get(item, "code") == Json(code)) return true;
    }
    return false;
}

bool has_studio_issue(const std::vector<genko::studio::Issue>& issues, const std::string& code) {
    return std::any_of(issues.begin(), issues.end(), [&](const genko::studio::Issue& i) { return i.code == code; });
}

const genko::core::StoryLine* find_story_line(const Document& doc, const std::string& id) {
    for (const genko::core::StoryLine& l : doc.story) {
        if (l.id == id) return &l;
    }
    return nullptr;
}

Json base_bible() {
    return Json::object({
        {"title", "春風の議長"},
        {"author", "テスト作家"},
        {"logline", "放課後の教室でハト6羽と議会を開く男子中学生2人のシュールギャグ"},
        {"plot", "湊がハト議会を開会し、眼鏡の副議長・葵が加わるが全員に否決される"},
        {"themes", Json::array({"シュール", "放課後"})},
        {"characters",
         Json::array({
             Json::object({
                 {"id", "minato"},
                 {"name", "白鳥湊"},
                 {"role", "protagonist"},
                 {"age", 14},
                 {"look",
                  Json::object({
                      {"hair", "白抜きのふわふわ短髪"},
                      {"hair_value", "white"},
                      {"clothes_value", "white"},
                      {"eyes", "小さな点目"},
                      {"build", "細身"},
                      {"height_cm", 163},
                      {"outfits", Json::array({Json::object({{"id", "default"}, {"desc", "白い開襟シャツの制服"}})})},
                      {"marks", Json::array()},
                      {"silhouette", "ふわふわ短髪と開襟シャツ"},
                  })},
                 {"speech", Json::object({{"first_person", "僕"}, {"tone", "大真面目"}})},
                 {"tokens_en", "slim 14yo boy, fluffy white short hair, open-collar white shirt"},
             }),
             Json::object({
                 {"id", "aoi"},
                 {"name", "藤堂葵"},
                 {"role", "deuteragonist"},
                 {"age", 14},
                 {"look",
                  Json::object({
                      {"hair", "耳の出た端正なストレート短髪"},
                      {"hair_value", "white"},
                      {"clothes_value", "tone"},
                      {"eyes", "切れ長の点目"},
                      {"build", "やや長身"},
                      {"height_cm", 168},
                      {"outfits", Json::array({Json::object({{"id", "default"}, {"desc", "細ネクタイとVネックベスト"}})})},
                      {"marks", Json::array({"極細の丸フレーム眼鏡", "細ネクタイ"})},
                      {"silhouette", "丸眼鏡とVネックベスト"},
                  })},
                 {"speech", Json::object({{"first_person", "私"}, {"tone", "冷静"}})},
                 {"tokens_en", "tall 14yo boy, ultra-thin round wire glasses, neat straight hair, thin tie and vest"},
             }),
         })},
        {"locations",
         Json::array({Json::object({
             {"id", "classroom"},
             {"name", "放課後の教室"},
             {"desc", "木漏れ日の差す中学校の教室"},
             {"times", Json::array({"evening"})},
             {"spatial",
              Json::object({
                  {"north", "黒板と教卓"},
                  {"east", "校庭に面した大きな窓"},
                  {"south", "背面ロッカー"},
                  {"west", "廊下側の木製引き戸"},
                  {"furniture_facing", "north"},
              })},
         })})},
        {"props",
         Json::array({
             Json::object({{"id", "pigeons"}, {"name", "ハト議員団"}, {"desc", "白いハトたち"}, {"tokens_en", "white pigeons"}}),
             Json::object({{"id", "workbook"}, {"name", "数学ワーク"}, {"desc", "白紙で開かれた問題集"}, {"tokens_en", "open blank math workbook"}}),
         })},
        {"style",
         Json::object({
             {"notes", Json::array({"70年代少女漫画風の繊細な丸ペン線"})},
             {"allow_border_overlap", true},
             {"border_style", "maru_pen"},
         })},
        {"constraints", Json::array({"画像内に文字を描かない"})},
    });
}

}  // namespace

class TestP0P2Upgrades : public QObject {
    Q_OBJECT

private slots:
    // P0-A1 & P0-A2: Pre-press checks detect face coverage, 1-char orphan wraps, balloon contour overflow,
    // inward tail hitting glyphs, and outward tail stabbing face_core; edit_line(auto_fit=true) fixes sizing cleanly.
    void testP0ChecksAndAutoFit() {
        Document doc = genko::core::new_episode("p0_checks", Num(1), 1, genko::core::PageSpec::b4_comic());
        const std::string fid = doc.page(0).leaf_frames().front()->id;

        // Report a non-stale face region on the panel: [60, 70, 40, 45] mm -> face_core ~ [66, 83.5, 28, 27.9] mm.
        doc = genko::service::apply_ops(
            doc,
            Json::array({
                Json::object({{"op", "set_panel"},
                              {"page", 1},
                              {"frame_id", fid},
                              {"set",
                               Json::object({{"regions",
                                              Json::array({Json::object(
                                                  {{"kind", "face"}, {"char", "aoi"}, {"rect_mm", Json::array({60.0, 70.0, 40.0, 45.0})}})})}})}}),
                // Line 1: Balloon directly over Aoi's face_core.
                Json::object({{"op", "add_line"},
                              {"id", "L_face"},
                              {"page", 1},
                              {"frame_id", fid},
                              {"text", "議長、定足数です"},
                              {"balloon", "speech"},
                              {"x_mm", 62.0},
                              {"y_mm", 78.0},
                              {"w_mm", 34.0},
                              {"h_mm", 38.0}}),
                // Line 2: Narrow/short balloon with fixed size_mm=5.0 causing a 1-char orphan wrap ("ひとりにはしない" + "よ").
                Json::object({{"op", "add_line"},
                              {"id", "L_orphan"},
                              {"page", 1},
                              {"frame_id", fid},
                              {"text", "ひとりにはしないよ"},
                              {"balloon", "speech"},
                              {"x_mm", 130.0},
                              {"y_mm", 70.0},
                              {"w_mm", 22.0},
                              {"h_mm", 44.0},
                              {"style", Json::object({{"size_mm", 5.0}})}}),
                // Line 3: Fixed large size_mm=7.5 inside a tiny 14x16mm oval -> balloon_text_overflow.
                Json::object({{"op", "add_line"},
                              {"id", "L_overflow"},
                              {"page", 1},
                              {"frame_id", fid},
                              {"text", "開会\n宣言"},
                              {"balloon", "speech"},
                              {"x_mm", 130.0},
                              {"y_mm", 135.0},
                              {"w_mm", 14.0},
                              {"h_mm", 16.0},
                              {"style", Json::object({{"size_mm", 7.5}})}}),
                // Line 4: Inward tail notch cutting right into the center of the rendered glyph column.
                Json::object({{"op", "add_line"},
                              {"id", "L_inward"},
                              {"page", 1},
                              {"frame_id", fid},
                              {"text", "……っ"},
                              {"balloon", "speech"},
                              {"x_mm", 60.0},
                              {"y_mm", 150.0},
                              {"w_mm", 22.0},
                              {"h_mm", 30.0},
                              {"tails", Json::array({Json::object({{"to", Json::array({71.0, 165.0})}, {"kind", "inward"}, {"width_mm", 5.0}})})}}),
                // Line 5: Outward tail tip stabbing directly inside Aoi's face_core (78, 95).
                Json::object({{"op", "add_line"},
                              {"id", "L_stab"},
                              {"page", 1},
                              {"frame_id", fid},
                              {"text", "反対！"},
                              {"balloon", "speech"},
                              {"x_mm", 108.0},
                              {"y_mm", 75.0},
                              {"w_mm", 18.0},
                              {"h_mm", 28.0},
                              {"tail", Json::array({78.0, 95.0})}}),
            }),
            "human:tester").doc;

        const Json issues1 = genko::formats::checks::page_issues(doc, doc.page(0));
        QVERIFY2(has_issue_code(issues1, "balloon_covers_face"), issues1.dump().c_str());
        QVERIFY2(has_issue_code(issues1, "text_orphan_wrap"), issues1.dump().c_str());
        QVERIFY2(has_issue_code(issues1, "balloon_text_overflow"), issues1.dump().c_str());
        QVERIFY2(has_issue_code(issues1, "inward_tail_hits_text"), issues1.dump().c_str());
        QVERIFY2(has_issue_code(issues1, "tail_hits_face"), issues1.dump().c_str());

        // Now fix L_orphan and L_overflow using edit_line(auto_fit=true), move L_face clear, and pull L_stab short of face!
        const genko::core::StoryLine* before_orphan = find_story_line(doc, "L_orphan");
        QVERIFY(before_orphan != nullptr);
        const double old_cx = before_orphan->x_mm.value() + before_orphan->w_mm.value() * 0.5;
        const double old_cy = before_orphan->y_mm.value() + before_orphan->h_mm.value() * 0.5;

        doc = genko::service::apply_ops(
            doc,
            Json::array({
                Json::object({{"op", "move_line"}, {"id", "L_face"}, {"x_mm", 42.0}, {"y_mm", 210.0}}),
                Json::object({{"op", "edit_line"}, {"id", "L_orphan"}, {"text", "ひとりには\nしないよ"}, {"auto_fit", true}}),
                Json::object({{"op", "edit_line"}, {"id", "L_overflow"}, {"auto_fit", true}}),
                Json::object({{"op", "move_line"},
                              {"id", "L_inward"},
                              {"w_mm", 28.0},
                              {"tails", Json::array({Json::object({{"to", Json::array({61.0, 152.0})}, {"kind", "inward"}, {"width_mm", 1.8}})})}}),
                Json::object({{"op", "move_line"}, {"id", "L_stab"}, {"tail", Json::array({103.0, 92.0})}}),
            }),
            "human:tester").doc;

        const genko::core::StoryLine* after_orphan = find_story_line(doc, "L_orphan");
        QVERIFY(after_orphan != nullptr);
        // Center preserved within rounding tolerance!
        QVERIFY(std::fabs((after_orphan->x_mm.value() + after_orphan->w_mm.value() * 0.5) - old_cx) < 0.1);
        QVERIFY(std::fabs((after_orphan->y_mm.value() + after_orphan->h_mm.value() * 0.5) - old_cy) < 0.1);

        const Json issues2 = genko::formats::checks::page_issues(doc, doc.page(0));
        QVERIFY2(!has_issue_code(issues2, "balloon_covers_face"), issues2.dump().c_str());
        QVERIFY2(!has_issue_code(issues2, "text_orphan_wrap"), issues2.dump().c_str());
        QVERIFY2(!has_issue_code(issues2, "balloon_text_overflow"), issues2.dump().c_str());
        QVERIFY2(!has_issue_code(issues2, "inward_tail_hits_text"), issues2.dump().c_str());
        QVERIFY2(!has_issue_code(issues2, "tail_hits_face"), issues2.dump().c_str());
    }

    // P0-A3: A solo on-screen speaker receives a normal speech tail (matching Japanese manga grammar where tail-less
    // ovals signify off-screen voices), while an off-screen speaker still gets no tail.
    void testP0SoloCharacterTailPreserved() {
        QTemporaryDir dir;
        StudioService agent(utf8_path(dir.path()), "ai:test");
        QVERIFY(agent.call("create_project", Json::array(),
                           Json::object({{"name", "solo.genko"}, {"title", "春風の議長"}, {"pages", 1}, {"autonomy", "review_at_end"}}))
                    .ok);
        QVERIFY(agent.call("set_bible", Json::array(), Json::object({{"project", "solo.genko"}, {"bible", base_bible()}, {"commit", true}})).ok);
        const Json script = Json::object({{"scenes",
                                           Json::array({Json::object(
                                               {{"id", "s1"},
                                                {"summary", "1人コマとオフセリフ"},
                                                {"location_id", "classroom"},
                                                {"time", "evening"},
                                                {"beats",
                                                 Json::array({
                                                     Json::object({{"id", "b1"},
                                                                   {"kind", "dialogue"},
                                                                   {"speaker_id", "minato"},
                                                                   {"text", "これより開会する"},
                                                                   {"emotion", "serious"},
                                                                   {"page", 1},
                                                                   {"reveal", false}}),
                                                     Json::object({{"id", "b2"},
                                                                   {"kind", "dialogue"},
                                                                   {"speaker_id", "aoi"},
                                                                   {"text", "待て議長"},
                                                                   {"emotion", "calm"},
                                                                   {"page", 1},
                                                                   {"reveal", false}}),
                                                 })}})})}});
        QVERIFY(agent.call("set_script", Json::array(), Json::object({{"project", "solo.genko"}, {"script", script}, {"commit", true}})).ok);
        const Json plan = Json::object({
            {"page", 1},
            {"turn_role", "normal"},
            {"template", nullptr},
            {"tiers", Json::array({Json::object({{"h", 1.0}, {"cols", Json::array({Json::object({{"slot", "p1"}, {"w", 1.0}, {"rows", nullptr}})})}})})},
            {"panels",
             Json::array({Json::object({
                 {"slot", "p1"},
                 {"shot", "FS"},
                 {"angle", "eye"},
                 {"location_id", "classroom"},
                 {"time", "evening"},
                 // Only minato is on-screen; aoi is off-screen!
                 {"characters",
                  Json::array({Json::object({{"id", "minato"},
                                             {"pose", "教卓に立つ"},
                                             {"expression", "大真面目"},
                                             {"facing", "front"},
                                             {"pos", "center"},
                                             {"scale", 0.7},
                                             {"tag", nullptr}})})},
                 {"action", "湊が1人で立ち、廊下から葵の声が入る"},
                 {"emotion", "serious"},
                 {"fx", Json::array()},
                 {"emphasis", 0.5},
                 {"cross", false},
                 {"beat_ids", Json::array({"b1", "b2"})},
                 {"lines",
                  Json::array({
                      Json::object({{"beat_id", "b1"}, {"balloon", "speech"}, {"breaks", Json::array({"これより", "開会する"})}}),
                      Json::object({{"beat_id", "b2"}, {"balloon", "speech"}, {"breaks", Json::array({"待て議長"})}}),
                  })},
             })})},
        });
        const ToolResult sub = agent.call("submit_name", Json::array(), Json::object({{"project", "solo.genko"}, {"plan", plan}, {"commit", true}}));
        QVERIFY2(sub.ok, sub.to_dict().dump().c_str());

        const Document loaded = genko::service::load_episode(utf8_path(dir.path()) / "solo.genko");
        QCOMPARE(loaded.story.size(), std::size_t{2});
        // On-screen solo speaker (minato) HAS an outward speech tail; off-screen speaker (aoi, speaking from corridor)
        // receives an inward notch (裏ツノ) inside its own balloon rather than pointing an outward tail at minato!
        QVERIFY2(loaded.story[0].tail.has_value(), "On-screen solo speaker must receive a speech tail");
        QVERIFY2(!genko::core::tail_hidden(loaded.story[0], Json::array({loaded.story[0].tail->x.value(), loaded.story[0].tail->y.value()})),
                 "On-screen speaker tail must protrude outward");
        QVERIFY2(!loaded.story[1].tails.empty() && loaded.story[1].tails[0].value("kind", std::string()) == "inward",
                 "Off-screen speaker must receive an inward (裏ツノ) tail rather than an outward tail");
    }

    // P0-B1 & P0-B2: Bleed panel trim_safe prevents foreground ink at outer bleed edges from being sliced off at trim;
    // stylecat preserves `?model=gemini-nano-banana-3` across HTTP requests, saved source, and newer().
    void testP0BleedTrimSafeAndStylecatModelQuery() {
        QTemporaryDir dir;
        // --- Part 1: stylecat `?model=` HTTP server verification ---
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const quint16 port = server.serverPort();
        const std::string base_url = "http://127.0.0.1:" + std::to_string(port);
        std::vector<std::string> seen_paths;

        QObject::connect(&server, &QTcpServer::newConnection, [&]() {
            while (QTcpSocket* sock = server.nextPendingConnection()) {
                QObject::connect(sock, &QTcpSocket::readyRead, [sock, &seen_paths, &base_url]() {
                    const QByteArray req = sock->readAll();
                    const int sp1 = req.indexOf(' ');
                    const int sp2 = req.indexOf(' ', sp1 + 1);
                    const std::string path = (sp1 > 0 && sp2 > sp1) ? req.mid(sp1 + 1, sp2 - sp1 - 1).toStdString() : std::string();
                    seen_paths.push_back(path);

                    if (path == "/v1/styles/shojo-70s?model=gemini-nano-banana-3") {
                        render::Image sample = render::Image::create("L", render::Size{64, 64}, render::Ink(245));
                        const Json body = Json::object({
                            {"id", "shojo-70s"},
                            {"title", "70年代少女漫画・丸ペン"},
                            {"path", Json::array({"少女漫画", "70年代"})},
                            {"summary", "極細丸ペンの叙情白抜き"},
                            {"level", 3},
                            {"expression", "mono"},
                            {"version", 2},
                            {"updated_at", "2026-12-28T00:00:00Z"},
                            {"prompt", Json::object({{"ja", "70年代少女漫画の極細丸ペン白抜き線画。"}, {"en", "1970s shojo fine maru-pen."}, {"tags", "1970s shojo"}})},
                            {"avoid", Json::array({"screentone"})},
                            {"samples", Json::array({Json::object({{"url", base_url + "/sample.png"}})})},
                        });
                        const QByteArray payload = QByteArray::fromStdString(body.dump());
                        sock->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(payload.size()) +
                                    "\r\nConnection: close\r\n\r\n" + payload);
                    } else if (path == "/sample.png") {
                        render::Image sample = render::Image::create("L", render::Size{64, 64}, render::Ink(245));
                        const QByteArray png = QByteArray::fromStdString(png_of(sample));
                        sock->write("HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: " + QByteArray::number(png.size()) +
                                    "\r\nConnection: close\r\n\r\n" + png);
                    } else if (path == "/v1/tree") {
                        const QByteArray payload = R"({"nodes":[]})";
                        sock->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(payload.size()) +
                                    "\r\nConnection: close\r\n\r\n" + payload);
                    } else {
                        // Crucial: /v1/styles/shojo-70s WITHOUT ?model=gemini-nano-banana-3 returns 404!
                        const QByteArray payload = R"({"error":"not found without model"})";
                        sock->write("HTTP/1.1 404 Not Found\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(payload.size()) +
                                    "\r\nConnection: close\r\n\r\n" + payload);
                    }
                    sock->disconnectFromHost();
                });
            }
        });

        ScopedEnv catalog_env("GENKO_STYLE_CATALOG", base_url);
        StudioService agent(utf8_path(dir.path()), "ai:test");
        QVERIFY(agent.call("create_project", Json::array(),
                           Json::object({{"name", "bleed.genko"}, {"title", "春風の議長"}, {"pages", 1}, {"autonomy", "review_at_end"}}))
                    .ok);

        const std::string shared_url = base_url + "/n/shojo-70s?lang=ja&model=gemini-nano-banana-3";
        const ToolResult cat_res = agent.call("style_catalog", Json::array(), Json::object({{"style_id", shared_url}}));
        QVERIFY2(cat_res.ok, cat_res.to_dict().dump().c_str());
        QCOMPARE(cat_res.data["style"]["id"], Json("shojo-70s"));
        QVERIFY(cat_res.data["page_url"].get<std::string>().find("model=gemini-nano-banana-3") != std::string::npos);

        const ToolResult use_res =
            agent.call("use_style", Json::array(), Json::object({{"project", "bleed.genko"}, {"style_id", shared_url}, {"commit", true}}));
        QVERIFY2(use_res.ok, use_res.to_dict().dump().c_str());

        // Verify project.json kept `?model=gemini-nano-banana-3` in source and `style_catalog(project=...)` (`newer`) also passes `?model=`!
        const ToolResult proj_cat = agent.call("style_catalog", Json::array(), Json::object({{"project", "bleed.genko"}}));
        QVERIFY2(proj_cat.ok, proj_cat.to_dict().dump().c_str());
        QVERIFY(proj_cat.data["newer"].is_null());
        QVERIFY(std::find(seen_paths.begin(), seen_paths.end(), "/v1/styles/shojo-70s?model=gemini-nano-banana-3") != seen_paths.end());

        // --- Part 2: Bleed panel `trim_safe` verification ---
        QVERIFY(agent.call("set_bible", Json::array(), Json::object({{"project", "bleed.genko"}, {"bible", base_bible()}, {"commit", true}})).ok);
        const Json script = Json::object({{"scenes",
                                           Json::array({Json::object({{"id", "s1"},
                                                                      {"summary", "断ち切りオチコマ"},
                                                                      {"location_id", "classroom"},
                                                                      {"time", "evening"},
                                                                      {"beats",
                                                                       Json::array({Json::object({{"id", "b1"},
                                                                                                  {"kind", "action"},
                                                                                                  {"speaker_id", nullptr},
                                                                                                  {"text", "ハト全員が背中を向け、手前の机に白紙ワークがある"},
                                                                                                  {"emotion", "deadpan"},
                                                                                                  {"page", 1},
                                                                                                  {"reveal", false}})})}})})}});
        QVERIFY(agent.call("set_script", Json::array(), Json::object({{"project", "bleed.genko"}, {"script", script}, {"commit", true}})).ok);
        const Json plan = Json::object({
            {"page", 1},
            {"turn_role", "normal"},
            {"template", nullptr},
            {"tiers",
             Json::array({
                 Json::object({{"h", 0.5}, {"cols", Json::array({Json::object({{"slot", "p1"}, {"w", 1.0}, {"rows", nullptr}})})}}),
                 Json::object({{"h", 0.5}, {"cols", Json::array({Json::object({{"slot", "p2"}, {"w", 1.0}, {"rows", nullptr}})})}}),
             })},
            {"panels",
             Json::array({
                 Json::object({{"slot", "p1"},
                               {"shot", "LS"},
                               {"angle", "eye"},
                               {"location_id", "classroom"},
                               {"time", "evening"},
                               {"characters", Json::array()},
                               {"action", "静かな教室"},
                               {"emotion", "calm"},
                               {"fx", Json::array()},
                               {"emphasis", 0.3},
                               {"cross", false},
                               {"beat_ids", Json::array()},
                               {"lines", Json::array()}}),
                 Json::object({{"slot", "p2"},
                               {"shot", "FS"},
                               {"angle", "eye"},
                               {"location_id", "classroom"},
                               {"time", "evening"},
                               {"characters", Json::array()},
                               {"action", "手前の机の上に白紙ワーク"},
                               {"emotion", "deadpan"},
                               {"fx", Json::array()},
                               {"emphasis", 0.8},
                               {"cross", false},
                               {"bleed", true},
                               {"beat_ids", Json::array({"b1"})},
                               {"lines", Json::array()}}),
             })},
        });
        QVERIFY(agent.call("submit_name", Json::array(), Json::object({{"project", "bleed.genko"}, {"plan", plan}, {"commit", true}})).ok);

        const Document doc_before = genko::service::load_episode(utf8_path(dir.path()) / "bleed.genko");
        const std::string bleed_fid = doc_before.page(0).leaf_frames().at(1)->id;
        const ToolResult greq =
            agent.call("generation_request", Json::array(), Json::object({{"project", "bleed.genko"}, {"page", 1}, {"frame_id", bleed_fid}}));
        QVERIFY2(greq.ok, greq.to_dict().dump().c_str());
        const std::string req_id = greq.data["request"]["id"].get<std::string>();

        // Draw a white manga image with a dark black "math workbook" bar right near the bottom edge (rows 865..895 of 900 px)!
        // Without trim_safe, a bottom bleed panel extends to y=342mm while trim ends at y=337mm, slicing off the bottom ~15%!
        render::Image art = render::Image::create("L", render::Size{1600, 900}, render::Ink(252));
        art.paste(render::Ink(15), render::Box{500, 860, 1100, 896});  // dark prop right at the bottom edge
        const fs::path inbox_file = utf8_path(dir.path()) / "bleed.genko" / "studio" / "inbox" / req_id / "p2.png";
        fs::create_directories(inbox_file.parent_path());
        genko::storage::write_atomic(inbox_file, png_of(art));

        const ToolResult taken = agent.call("take_panel_art", Json::array(),
                                            Json::object({{"project", "bleed.genko"},
                                                          {"request_id", req_id},
                                                          {"image", Json::object({{"file", "studio/inbox/" + req_id + "/p2.png"}, {"origin", kAgentOrigin}})},
                                                          {"crop01", "auto"},
                                                          {"upscale", false}}));
        QVERIFY2(taken.ok, taken.to_dict().dump().c_str());
        bool ran_trim_safe = false;
        for (const Json& s : taken.data["steps"]) {
            if (s.value("step", std::string()) == "trim_safe") ran_trim_safe = true;
        }
        QVERIFY2(ran_trim_safe, taken.data["steps"].dump().c_str());

        // Render trimmed page (cut to trim_rect_mm!) and verify the dark workbook bar is 100% preserved inside trim!
        const Document doc_after = genko::service::load_episode(utf8_path(dir.path()) / "bleed.genko");
        const render::Image trimmed_page = genko::formats::trimmed(doc_after.page(0), doc_after, 72);
        const render::Image gray_trim = trimmed_page.convert("L");
        int dark_pixels_near_bottom = 0;
        for (int y = gray_trim.height() * 4 / 5; y < gray_trim.height(); ++y) {
            for (int x = gray_trim.width() / 3; x < gray_trim.width() * 2 / 3; ++x) {
                if (gray_trim.getpixel(x, y)[0] < 60.0) ++dark_pixels_near_bottom;
            }
        }
        QVERIFY2(dark_pixels_near_bottom > 100, "Bottom prop must survive inside trim_rect_mm thanks to trim_safe!");
    }

    // P1: Schema unlock (none, flash, diamond, group, ruby_runs, emphasis_runs, fill_tone, diamond_breaks, auto_tcy,
    // pinned), finish_page pinned balloon protection, single-page subset export, and SNS right-to-left spread export.
    void testP1SchemaUnlockDiamondAutoTcyPinnedAndExport() {
        // 1. Direct verification of diamond_breaks & auto_tcy_runs
        const std::vector<std::string> diamond = genko::service::letter::diamond_breaks("本日の定例議会は定足数に達したため開会する");
        QCOMPARE(diamond.size(), std::size_t{3});
        const std::size_t c0 = genko::service::text::length(diamond[0]);
        const std::size_t c1 = genko::service::text::length(diamond[1]);
        const std::size_t c2 = genko::service::text::length(diamond[2]);
        QVERIFY2(c1 > c0 && c1 > c2 && c0 >= 2 && c2 >= 2,
                 ("Expected diamond profile (middle > outer), got: " + diamond[0] + " / " + diamond[1] + " / " + diamond[2]).c_str());

        const Json tcy = genko::service::letter::auto_tcy_runs("定足数24羽だと！？そんな!?");
        QVERIFY(tcy.is_array() && tcy.size() >= 3);

        // 2. Full 2-page project exercising unlocked name_plan@1 fields, pinned balloon protection, and export enhancements
        QTemporaryDir dir;
        const fs::path root = utf8_path(dir.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array(),
                           Json::object({{"name", "p1.genko"}, {"title", "春風の議長"}, {"pages", 2}, {"autonomy", "review_at_end"}}))
                    .ok);
        QVERIFY(agent.call("set_bible", Json::array(), Json::object({{"project", "p1.genko"}, {"bible", base_bible()}, {"commit", true}})).ok);

        // Approve simple line-art character sheets so official/subset HumanService export passes preflight cleanly.
        for (const std::pair<const char*, int>& ch_spec : {std::pair{"minato", 30}, std::pair{"aoi", 120}}) {
            const ToolResult sreq =
                agent.call("generation_request", Json::array(), Json::object({{"project", "p1.genko"}, {"character_id", ch_spec.first}}));
            QVERIFY(sreq.ok);
            const std::string rid = sreq.data["request"]["id"].get<std::string>();
            render::Image sheet = render::Image::create("L", render::Size{1200, 1200}, render::Ink(250));
            // Distinct features so sheet_visually_similar doesn't trigger here
            sheet.paste(render::Ink(20), render::Box{350, 150, 850, 150 + ch_spec.second * 3});
            const fs::path sf = root / "p1.genko" / "studio" / "inbox" / rid / "s.png";
            fs::create_directories(sf.parent_path());
            genko::storage::write_atomic(sf, png_of(sheet));
            const ToolResult imp =
                agent.call("import_images", Json::array(),
                           Json::object({{"project", "p1.genko"},
                                         {"request_id", rid},
                                         {"images", Json::array({Json::object({{"file", "studio/inbox/" + rid + "/s.png"}, {"origin", kAgentOrigin}})})}}));
            QVERIFY(imp.ok);
            HumanService(root / "p1.genko", "human:editor").approve_sheet(Json(ch_spec.first), imp.data["candidates"][0]);
        }

        const Json script = Json::object({
            {"scenes",
             Json::array({Json::object({
                 {"id", "s1"},
                 {"summary", "2ページ構成"},
                 {"location_id", "classroom"},
                 {"time", "evening"},
                 {"beats",
                  Json::array({
                      Json::object({{"id", "b1"},
                                    {"kind", "dialogue"},
                                    {"speaker_id", "minato"},
                                    {"text", "本日の定例議会は24羽の定足数に達したため開会する！？"},
                                    {"emotion", "serious"},
                                    {"page", 1},
                                    {"reveal", false}}),
                      Json::object({{"id", "b2"},
                                    {"kind", "monologue"},
                                    {"speaker_id", "aoi"},
                                    {"text", "また始まった……"},
                                    {"emotion", "calm"},
                                    {"page", 1},
                                    {"reveal", false}}),
                      Json::object({{"id", "b3"},
                                    {"kind", "dialogue"},
                                    {"speaker_id", "aoi"},
                                    {"text", "全会一致で否決だ"},
                                    {"emotion", "deadpan"},
                                    {"page", 2},
                                    {"reveal", true}}),
                  })},
             })})},
        });
        QVERIFY(agent.call("set_script", Json::array(), Json::object({{"project", "p1.genko"}, {"script", script}, {"commit", true}})).ok);

        const Json plan1 = Json::object({
            {"page", 1},
            {"turn_role", "hook"},
            {"template", nullptr},
            {"tiers", Json::array({Json::object({{"h", 1.0}, {"cols", Json::array({Json::object({{"slot", "p1"}, {"w", 1.0}, {"rows", nullptr}})})}})})},
            {"panels",
             Json::array({Json::object({
                 {"slot", "p1"},
                 {"shot", "FS"},
                 {"angle", "eye"},
                 {"location_id", "classroom"},
                 {"time", "evening"},
                 {"characters",
                  Json::array({Json::object({{"id", "minato"},
                                             {"pose", "起立"},
                                             {"expression", "真剣"},
                                             {"facing", "front"},
                                             {"pos", "center"},
                                             {"scale", 0.7},
                                             {"tag", nullptr}})})},
                 {"action", "湊が開会を宣言する"},
                 {"emotion", "serious"},
                 {"fx", Json::array()},
                 {"emphasis", 0.6},
                 {"cross", false},
                 {"beat_ids", Json::array({"b1", "b2"})},
                 {"lines",
                  Json::array({
                      // Unlocked P1 fields: diamond_breaks, auto_tcy, ruby_runs, emphasis_runs, fill_tone, pinned!
                      Json::object({{"beat_id", "b1"},
                                    {"balloon", "speech"},
                                    {"breaks", Json::array({"本日の定例議会は24羽の定足数に達したため開会する！？"})},
                                    {"diamond_breaks", true},
                                    {"auto_tcy", true},
                                    {"ruby_runs", Json::array({Json::array({"定足数", "ていそくすう"})})},
                                    {"emphasis_runs", Json::array({"開会"})},
                                    {"fill_tone", Json::object({{"density", 0.12}})},
                                    {"pinned", true}}),
                      // Unlocked P1 balloon: "none" (borderless monologue)
                      Json::object({{"beat_id", "b2"}, {"balloon", "none"}, {"breaks", Json::array({"また始まった……"})}}),
                  })},
             })})},
        });
        const ToolResult sub1 = agent.call("submit_name", Json::array(), Json::object({{"project", "p1.genko"}, {"plan", plan1}, {"commit", true}}));
        QVERIFY2(sub1.ok, sub1.to_dict().dump().c_str());

        const Json plan2 = Json::object({
            {"page", 2},
            {"turn_role", "reveal"},
            {"template", nullptr},
            {"tiers", Json::array({Json::object({{"h", 1.0}, {"cols", Json::array({Json::object({{"slot", "p1"}, {"w", 1.0}, {"rows", nullptr}})})}})})},
            {"panels",
             Json::array({Json::object({
                 {"slot", "p1"},
                 {"shot", "LS"},
                 {"angle", "eye"},
                 {"location_id", "classroom"},
                 {"time", "evening"},
                 {"characters", Json::array()},
                 {"action", "否決"},
                 {"emotion", "deadpan"},
                 {"fx", Json::array()},
                 {"emphasis", 0.9},
                 {"cross", false},
                 {"bleed", true},
                 {"beat_ids", Json::array({"b3"})},
                 {"lines", Json::array({Json::object({{"beat_id", "b3"}, {"balloon", "flash"}, {"breaks", Json::array({"全会一致で", "否決だ"})}})})},
             })})},
        });
        const ToolResult sub2 = agent.call("submit_name", Json::array(), Json::object({{"project", "p1.genko"}, {"plan", plan2}, {"commit", true}}));
        QVERIFY2(sub2.ok, sub2.to_dict().dump().c_str());

        // Record pinned line 0's exact position, then place a reported face directly under it and run finish_page(commit=true).
        // Because line 0 is `pinned: true`, finish_page MUST NOT relocate it!
        const Document before_finish = genko::service::load_episode(root / "p1.genko");
        const genko::core::StoryLine& pinned_line = before_finish.story.at(0);
        QCOMPARE(pinned_line.style.value("pinned", false), true);
        QCOMPARE(pinned_line.ruby_runs.size(), std::size_t{1});
        QCOMPARE(pinned_line.emphasis_runs.size(), std::size_t{1});
        QVERIFY(!pinned_line.style_runs.empty());  // auto_tcy populated style_runs!
        const double pinned_x = pinned_line.x_mm.value();
        const double pinned_y = pinned_line.y_mm.value();

        // Adopt panel art for Page 1 & Page 2 (Page 1 pure black border, Page 2 pure grey center so we can verify right-to-left spread order!)
        for (int pg = 1; pg <= 2; ++pg) {
            const std::string fid = before_finish.page(static_cast<std::size_t>(pg - 1)).leaf_frames().front()->id;
            const ToolResult req = agent.call("generation_request", Json::array(), Json::object({{"project", "p1.genko"}, {"page", pg}, {"frame_id", fid}}));
            QVERIFY(req.ok);
            const std::string rid = req.data["request"]["id"].get<std::string>();
            render::Image img = render::Image::create("L", render::Size{1400, 1900}, render::Ink(pg == 1 ? 40 : 230));
            const fs::path af = root / "p1.genko" / "studio" / "inbox" / rid / "a.png";
            fs::create_directories(af.parent_path());
            genko::storage::write_atomic(af, png_of(img));
            QVERIFY(agent.call("take_panel_art", Json::array(),
                               Json::object({{"project", "p1.genko"},
                                             {"request_id", rid},
                                             {"image", Json::object({{"file", "studio/inbox/" + rid + "/a.png"}, {"origin", kAgentOrigin}})},
                                             {"regions",
                                              pg == 1 ? Json(Json::array({Json::object(
                                                            {{"kind", "face"}, {"char", "minato"}, {"box01", Json::array({0.05, 0.05, 0.9, 0.9})}})}))
                                                      : Json()}}))
                        .ok);
        }

        const ToolResult fin = agent.call("finish_page", Json::array(), Json::object({{"project", "p1.genko"}, {"page", 1}, {"commit", true}}));
        QVERIFY2(fin.ok, fin.to_dict().dump().c_str());
        const ToolResult fin2 = agent.call("finish_page", Json::array(), Json::object({{"project", "p1.genko"}, {"page", 2}, {"commit", true}}));
        QVERIFY2(fin2.ok, fin2.to_dict().dump().c_str());
        const Document after_finish = genko::service::load_episode(root / "p1.genko");
        QCOMPARE(after_finish.story.at(0).x_mm.value(), pinned_x);
        QCOMPARE(after_finish.story.at(0).y_mm.value(), pinned_y);

        // Approve name & art on pages 1 & 2, then test single-page subset export (`pages = {1}`) and SNS right-to-left spread export!
        HumanService human(root / "p1.genko", "human:editor");
        QVERIFY(genko::core::py_truthy(human.approve_name(Json::array({1, 2}))["ok"]));
        QVERIFY(genko::core::py_truthy(human.approve_art(Json::array({1, 2}))["ok"]));

        genko::service::OfficialExport sub_opts;
        sub_opts.pages = {1};
        sub_opts.force = true;
        const Json single_exp = human.export_book("png", root / "out_p1", sub_opts);
        QVERIFY2(genko::core::py_truthy(single_exp["ok"]), single_exp.dump().c_str());
        QCOMPARE(single_exp["files"].size(), std::size_t{1});

        genko::service::OfficialExport sns_opts;
        sns_opts.spreads = true;
        sns_opts.jpeg = false;  // PNG output (`--png`)
        sns_opts.long_edge = 1200;
        const Json sns_exp = human.export_book("sns", root / "out_sns", sns_opts);
        QVERIFY2(genko::core::py_truthy(sns_exp["ok"]), sns_exp.dump().c_str());
        // 2 single pages + 1 auto-paired right-to-left spread = 3 files!
        QCOMPARE(sns_exp["files"].size(), std::size_t{3});
        const fs::path spread_file = genko::core::path_from_utf8(sns_exp["files"][2].get<std::string>());
        const render::Image spread_img = render::open_image(genko::storage::read_file(spread_file)).convert("L");
        // Page 1 was dark (L~40) and Page 2 was bright (L~230); in right-bound Japanese manga, Page 1 is on the RIGHT and Page 2 is on the LEFT!
        const double left_luma = spread_img.getpixel(spread_img.width() / 4, spread_img.height() / 2)[0];
        const double right_luma = spread_img.getpixel(spread_img.width() * 3 / 4, spread_img.height() / 2)[0];
        QVERIFY2(left_luma > 180.0 && right_luma < 100.0,
                 ("Expected Page 2 (bright) on LEFT and Page 1 (dark) on RIGHT, got left=" + std::to_string(left_luma) +
                  ", right=" + std::to_string(right_luma))
                     .c_str());
    }

    // P2: Spatial location anchors, character visual distinction checks (bible + approved face sheets),
    // props_state count/state continuity, camera_monotony lint, and hand_pen / maru_pen organic panel borders.
    void testP2SpatialAnchorsCharacterDistinctionPropsStateAndHandPenBorders() {
        // 1. lint_bible character_visual_similarity warning when two boys share hair_value & clothes_value without glasses/marks
        Json similar_bible = base_bible();
        similar_bible["characters"][1]["look"]["clothes_value"] = "white";
        similar_bible["characters"][1]["look"]["marks"] = Json::array();
        similar_bible["characters"][1]["look"]["silhouette"] = "整った短髪と白いシャツ";
        const auto sim_issues = genko::service::lint::lint_bible(similar_bible);
        QVERIFY2(has_studio_issue(sim_issues, "character_visual_similarity"), "Expected character_visual_similarity when two boys lack markers");
        // With Aoi's round glasses + tone vest in base_bible(), character_visual_similarity disappears!
        const auto distinct_issues = genko::service::lint::lint_bible(base_bible());
        QVERIFY2(!has_studio_issue(distinct_issues, "character_visual_similarity"), "Glasses + clothes_value must clear character_visual_similarity");

        // 2. lint_name_plan: prop_count_inconsistent + camera_monotony
        const Json mono_script = Json::object({
            {"scenes",
             Json::array({Json::object({
                 {"id", "s1"},
                 {"summary", "ハト議会"},
                 {"location_id", "classroom"},
                 {"time", "evening"},
                 {"beats",
                  Json::array({
                      Json::object({{"id", "b1"}, {"kind", "action"}, {"speaker_id", nullptr}, {"text", "1"}, {"emotion", "calm"}, {"page", 1}, {"reveal", false}}),
                      Json::object({{"id", "b2"}, {"kind", "action"}, {"speaker_id", nullptr}, {"text", "2"}, {"emotion", "calm"}, {"page", 1}, {"reveal", false}}),
                      Json::object({{"id", "b3"}, {"kind", "action"}, {"speaker_id", nullptr}, {"text", "3"}, {"emotion", "calm"}, {"page", 1}, {"reveal", false}}),
                      Json::object({{"id", "b4"}, {"kind", "action"}, {"speaker_id", nullptr}, {"text", "4"}, {"emotion", "calm"}, {"page", 1}, {"reveal", false}}),
                  })},
             })})},
        });
        auto make_panel = [](const char* slot, const char* shot, const char* cam_dir, int pigeon_count) {
            return Json::object({
                {"slot", slot},
                {"shot", shot},
                {"angle", "eye"},
                {"location_id", "classroom"},
                {"time", "evening"},
                {"camera_facing", cam_dir},
                {"props", Json::array({"pigeons"})},
                {"props_state", Json::array({Json::object({{"id", "pigeons"}, {"count", pigeon_count}, {"state", "机の上に整列"}})})},
                {"characters", Json::array()},
                {"action", "議長を見つめている"},
                {"emotion", "calm"},
                {"fx", Json::array()},
                {"emphasis", 0.4},
                {"cross", false},
                {"bleed", std::string(slot) == "p4"},
                {"beat_ids", Json::array()},
                {"lines", Json::array()},
            });
        };
        const Json bad_plan = Json::object({
            {"page", 1},
            {"turn_role", "normal"},
            {"template", "four_tier"},
            {"tiers", nullptr},
            {"panels",
             Json::array({
                 make_panel("p1", "MCU", "west", 6),
                 make_panel("p2", "MS", "north", 6),
                 make_panel("p3", "MCU", "north", 4),  // Unexplained drop from 6 to 4 pigeons!
                 make_panel("p4", "MS", "north", 4),
             })},
        });
        const auto plan_issues = genko::service::lint::lint_name_plan(bad_plan, mono_script, base_bible(), 1);
        QVERIFY2(has_studio_issue(plan_issues, "prop_count_inconsistent"), "Expected prop_count_inconsistent on unexplained 6 -> 4 drop");
        QVERIFY2(has_studio_issue(plan_issues, "camera_monotony"), "Expected camera_monotony on 4 eye-level MS/MCU panels");

        // 3. Project test: spatial anchor prompts, props_state carry-forward, sheet_visually_similar preflight check, and maru_pen borders!
        QTemporaryDir dir;
        const fs::path root = utf8_path(dir.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array(),
                           Json::object({{"name", "p2.genko"}, {"title", "春風の議長"}, {"pages", 1}, {"autonomy", "review_at_end"}}))
                    .ok);
        QVERIFY(agent.call("set_bible", Json::array(), Json::object({{"project", "p2.genko"}, {"bible", base_bible()}, {"commit", true}})).ok);
        QVERIFY(agent.call("set_script", Json::array(), Json::object({{"project", "p2.genko"}, {"script", mono_script}, {"commit", true}})).ok);

        // Approve two nearly IDENTICAL line-art face sheets to verify `sheet_visually_similar` preflight warning!
        for (const char* cid : {"minato", "aoi"}) {
            const ToolResult sreq = agent.call("generation_request", Json::array(), Json::object({{"project", "p2.genko"}, {"character_id", cid}}));
            QVERIFY(sreq.ok);
            const std::string rid = sreq.data["request"]["id"].get<std::string>();
            render::Image clone_face = render::Image::create("L", render::Size{800, 800}, render::Ink(252));
            clone_face.paste(render::Ink(25), render::Box{280, 120, 520, 260});  // identical hair band
            clone_face.paste(render::Ink(20), render::Box{340, 310, 360, 330});  // identical left dot eye
            clone_face.paste(render::Ink(20), render::Box{440, 310, 460, 330});  // identical right dot eye
            const fs::path sf = root / "p2.genko" / "studio" / "inbox" / rid / "s.png";
            fs::create_directories(sf.parent_path());
            genko::storage::write_atomic(sf, png_of(clone_face));
            const ToolResult imp =
                agent.call("import_images", Json::array(),
                           Json::object({{"project", "p2.genko"},
                                         {"request_id", rid},
                                         {"images", Json::array({Json::object({{"file", "studio/inbox/" + rid + "/s.png"}, {"origin", kAgentOrigin}})})}}));
            QVERIFY(imp.ok);
            HumanService(root / "p2.genko", "human:editor").approve_sheet(Json(cid), imp.data["candidates"][0], Json::array({0.1, 0.05, 0.8, 0.8}));
        }
        const ToolResult pf = agent.call("preflight", Json::array(), Json::object({{"project", "p2.genko"}, {"force", true}}));
        QVERIFY(has_issue_code(pf.data["warnings"], "sheet_visually_similar"));

        // Submit a 2-panel name: p1 faces "west" (looking at corridor door) with 6 pigeons; p2 faces "north" (looking at blackboard)
        // and only lists props: ["pigeons"] (testing automatic carry-forward of count: 6) and overrides border_style: "hand_pen".
        Json p2_panel = make_panel("p2", "FS", "north", 6);
        p2_panel["props_state"] = nullptr;  // omitted on p2: should inherit count=6 from p1!
        p2_panel["border_style"] = "hand_pen";
        p2_panel["bleed"] = false;
        Json p1_panel = make_panel("p1", "LS", "west", 6);
        p1_panel["bleed"] = false;
        const Json spatial_plan = Json::object({
            {"page", 1},
            {"turn_role", "normal"},
            {"template", nullptr},
            {"tiers",
             Json::array({
                 Json::object({{"h", 0.5}, {"cols", Json::array({Json::object({{"slot", "p1"}, {"w", 1.0}, {"rows", nullptr}})})}}),
                 Json::object({{"h", 0.5}, {"cols", Json::array({Json::object({{"slot", "p2"}, {"w", 1.0}, {"rows", nullptr}})})}}),
             })},
            {"panels", Json::array({p1_panel, p2_panel})},
        });
        const ToolResult sub =
            agent.call("submit_name", Json::array(), Json::object({{"project", "p2.genko"}, {"plan", spatial_plan}, {"commit", true}}));
        QVERIFY2(sub.ok, sub.to_dict().dump().c_str());

        const Document doc = genko::service::load_episode(root / "p2.genko");
        const auto leaves = doc.page(0).leaf_frames();
        QCOMPARE(leaves.size(), std::size_t{2});
        // p1 inherited bible.style.border_style == "maru_pen"; p2 overrode border_style == "hand_pen"!
        QVERIFY(leaves[0]->line.has_value());
        QCOMPARE((*leaves[0]->line)["kind"], Json("maru_pen"));
        QVERIFY(leaves[1]->line.has_value());
        QCOMPARE((*leaves[1]->line)["kind"], Json("hand_pen"));

        // Verify spatial anchor prompt math on p1 (camera_facing == "west"):
        // Looking west -> straight ahead = 廊下側の木製引き戸, right = 黒板と教卓, furniture_facing ("north") = 画面右方向（奥の壁とは直角）!
        const ToolResult req1 =
            agent.call("generation_request", Json::array(), Json::object({{"project", "p2.genko"}, {"page", 1}, {"frame_id", leaves[0]->id}}));
        QVERIFY2(req1.ok, req1.to_dict().dump().c_str());
        const std::string ja1 = req1.data["request"]["prompt"]["ja"].get<std::string>();
        QVERIFY2(ja1.find("画面奥（正面背景）は廊下側の木製引き戸") != std::string::npos, ja1.c_str());
        QVERIFY2(ja1.find("画面右方向（奥の壁とは直角）") != std::string::npos, ja1.c_str());
        QVERIFY2(ja1.find("正確に6個/羽") != std::string::npos, ja1.c_str());

        // Verify spatial anchor & props_state carry-forward on p2 (camera_facing == "north"):
        // Looking north -> right = 校庭に面した大きな窓, left = 廊下側の木製引き戸, furniture = 画面奥方向, and carried-forward 6 pigeons!
        const ToolResult req2 =
            agent.call("generation_request", Json::array(), Json::object({{"project", "p2.genko"}, {"page", 1}, {"frame_id", leaves[1]->id}}));
        QVERIFY2(req2.ok, req2.to_dict().dump().c_str());
        const std::string ja2 = req2.data["request"]["prompt"]["ja"].get<std::string>();
        QVERIFY2(ja2.find("画面右側は校庭に面した大きな窓") != std::string::npos, ja2.c_str());
        QVERIFY2(ja2.find("画面左側は廊下側の木製引き戸") != std::string::npos, ja2.c_str());
        QVERIFY2(ja2.find("正確に6個/羽") != std::string::npos, ja2.c_str());

        // Render the page with maru_pen / hand_pen borders and compare against a solid-border copy to confirm organic pen rendering!
        render::RenderOptions ropts;
        ropts.mode = "print";
        const render::Image hand_rendered = render::render_page(doc.page(0), 150, ropts, &doc).image;
        Document solid_doc = doc;
        solid_doc = genko::service::apply_ops(
            solid_doc,
            Json::array({
                Json::object({{"op", "set_frame"}, {"page", 1}, {"frame_id", leaves[0]->id}, {"line", nullptr}}),
                Json::object({{"op", "set_frame"}, {"page", 1}, {"frame_id", leaves[1]->id}, {"line", nullptr}}),
            }),
            "human:tester").doc;
        const render::Image solid_rendered = render::render_page(solid_doc.page(0), 150, ropts, &solid_doc).image;
        QVERIFY(hand_rendered.tobytes() != solid_rendered.tobytes());
    }

    // Balloon inner breathing margin (`padding_em`), vertical column centering (`align: "center"`), safety shrinking
    // (`auto_shrink` when `size_mm` is set inside a squeezed box), and `balloon_padding_tight` detection.
    void testCommercialBalloonPaddingCenteringAndTightCheck() {
        // 1. Katakana 14-char phrase upgrades from a top-heavy 3-col [6,5,3] wedge to a true 4-col diamond [2,4,5,3].
        const std::vector<std::string> math_cols =
            genko::service::letter::diamond_breaks("数学ワークの白紙提出について", 3);
        QVERIFY2(math_cols.size() >= 3, "Expected multi-column diamond split");
        std::size_t max_mid = 0;
        for (std::size_t m = 1; m + 1 < math_cols.size(); ++m) {
            max_mid = std::max(max_mid, genko::service::text::length(math_cols[m]));
        }
        QVERIFY2(genko::service::text::length(math_cols.front()) <= max_mid &&
                     genko::service::text::length(math_cols.back()) <= max_mid,
                 "Outer columns must never bulge past middle columns in diamond_breaks");

        // 2. Cramped balloon (`24.5 x 37.0 mm` with `size_mm: 4.7`, top-aligned [6,5,3]) triggers `balloon_padding_tight`
        //    even though ink doesn't cross outside 106% (`balloon_text_overflow`).
        Document doc = genko::core::new_episode("tight", Num(1), 1, genko::core::PageSpec::b4_comic());
        doc.studio = Json::object({{"autonomy", "review_at_end"}});
        const std::string fid = doc.page(0).leaf_frames().front()->id;
        doc = genko::service::apply_ops(
                  doc,
                  Json::array({Json::object({{"op", "add_line"},
                                             {"id", "l_tight"},
                                             {"page", 1},
                                             {"frame_id", fid},
                                             {"balloon", "speech"},
                                             {"text", "数学ワークの\n白紙提出に\nついて"},
                                             {"x_mm", 40.0},
                                             {"y_mm", 40.0},
                                             {"w_mm", 24.5},
                                             {"h_mm", 37.0},
                                             {"style", Json::object({{"size_mm", 4.7}})}})}),
                  "human:tester")
                  .doc;
        const Json tight_issues = genko::formats::checks::page_issues(doc, doc.page(0));
        QVERIFY2(has_issue_code(tight_issues, "balloon_padding_tight"), tight_issues.dump().c_str());

        // 3. `edit_line` with `auto_fit: true` applies `align: "center"` + `padding_em: 0.42` and eliminates `balloon_padding_tight`.
        doc = genko::service::apply_ops(
                  doc,
                  Json::array({Json::object({{"op", "edit_line"},
                                             {"id", "l_tight"},
                                             {"text", "数学\nワークの\n白紙提出に\nついて"},
                                             {"auto_fit", true}})}),
                  "human:tester")
                  .doc;
        const genko::core::StoryLine* fitted_line = find_story_line(doc, "l_tight");
        QVERIFY(fitted_line != nullptr);
        QCOMPARE(fitted_line->style["align"], Json("center"));
        QVERIFY(fitted_line->style.contains("padding_em") && fitted_line->style["padding_em"].get<double>() >= 0.4);
        const render::text::SetLayout sl_centered =
            render::text::set_layout(*fitted_line, 300, std::nullopt, render::text::LetterParts{false, true, false, false});
        QCOMPARE(sl_centered.set.align, std::string("center"));
        QCOMPARE(sl_centered.set.rows.size(), std::size_t{4});
        // Outer 2-char column "数学" must start vertically below the middle 5-char column "白紙提出に" (`start > 0`).
        QVERIFY2(sl_centered.set.rows[0].start > sl_centered.set.rows[2].start + 10.0,
                 "Shorter outer column must be vertically centered inside oval balloon");
        const Json roomy_issues = genko::formats::checks::page_issues(doc, doc.page(0));
        QVERIFY2(!has_issue_code(roomy_issues, "balloon_padding_tight"), roomy_issues.dump().c_str());
        QVERIFY2(!has_issue_code(roomy_issues, "balloon_text_overflow"), roomy_issues.dump().c_str());

        // 4. When a balloon box with `size_mm` + `padding_em` is manually squeezed smaller, `auto_shrink` steps `em` down
        //    so the inner white margin is preserved instead of jamming glyphs against the outline.
        const std::int64_t full_em = sl_centered.layout.em;
        doc = genko::service::apply_ops(
                  doc,
                  Json::array({Json::object({{"op", "move_line"}, {"id", "l_tight"}, {"w_mm", 22.0}, {"h_mm", 26.0}})}),
                  "human:tester")
                  .doc;
        const genko::core::StoryLine* squeezed_line = find_story_line(doc, "l_tight");
        QVERIFY(squeezed_line != nullptr);
        const render::text::Layout sl_shrunk = render::text::text_layout(*squeezed_line, 300);
        QVERIFY2(sl_shrunk.em < full_em, "Squeezed balloon with padding_em must auto-shrink em to preserve margin");
        const Json squeezed_issues = genko::formats::checks::page_issues(doc, doc.page(0));
        QVERIFY2(!has_issue_code(squeezed_issues, "balloon_text_overflow"), squeezed_issues.dump().c_str());
        QVERIFY2(!has_issue_code(squeezed_issues, "balloon_padding_tight"), squeezed_issues.dump().c_str());
    }

    // Panel edge & background fixes:
    // 1) SNS / `formats::trimmed` runs dot-free monochrome paper-white leveling (`finish = true, dots = false`) so AI
    //    off-white paper washes (e.g. 240 vs 255) never leave rectangular grey cutoff seams inside panels.
    // 2) `trim_safe` maps artwork across 100% of `trim_rect_mm` (`kTrimDriftMm = 0.0`) and mirror-extrudes outer print
    //    bleed so lines reach the very edge of the trimmed page without a 3mm white margin cutoff.
    // 3) `generation_request` prompts enforce edge-to-edge background lines without outer vignette margins, and
    //    `take_panel_art` auto-trims thin premature blank outer rims (`edge_trim`) so lines connect cleanly to panel borders.
    void testSnsWhitePointLevelingFullTrimBleedAndEdgeGapTrim() {
        QTemporaryDir dir;
        const fs::path root = utf8_path(dir.path());
        StudioService agent(root, "ai:test");
        QVERIFY(agent.call("create_project", Json::array(),
                           Json::object({{"name", "edge.genko"}, {"title", "端テスト"}, {"pages", 1}, {"autonomy", "review_at_end"}}))
                    .ok);
        Json bible = base_bible();
        bible["style"]["finish"] = Json::object({{"mode", "grayscale"}, {"white", 236}, {"black", 36}, {"hysteresis", true}});
        QVERIFY(agent.call("set_bible", Json::array(), Json::object({{"project", "edge.genko"}, {"bible", bible}, {"commit", true}})).ok);

        const Json script = Json::object({
            {"scenes",
             Json::array({Json::object({{"id", "s1"},
                                        {"summary", "教室"},
                                        {"location_id", "classroom"},
                                        {"time", "evening"},
                                        {"beats",
                                         Json::array({Json::object({{"id", "b1"},
                                                                    {"kind", "dialogue"},
                                                                    {"speaker_id", "aoi"},
                                                                    {"text", "窓まで描く"},
                                                                    {"emotion", "calm"},
                                                                    {"page", 1},
                                                                    {"reveal", false}})})}})})},
        });
        QVERIFY(agent.call("set_script", Json::array(), Json::object({{"project", "edge.genko"}, {"script", script}, {"commit", true}})).ok);

        const Json plan = Json::object({
            {"page", 1},
            {"turn_role", "normal"},
            {"template", nullptr},
            {"tiers",
             Json::array({
                 Json::object({{"h", 0.5}, {"cols", Json::array({Json::object({{"slot", "p1"}, {"w", 1.0}, {"rows", nullptr}})})}}),
                 Json::object({{"h", 0.5}, {"cols", Json::array({Json::object({{"slot", "p2"}, {"w", 1.0}, {"rows", nullptr}})})}}),
             })},
            {"panels",
             Json::array({
                 Json::object({{"slot", "p1"},
                               {"shot", "MS"},
                               {"angle", "eye"},
                               {"location_id", "classroom"},
                               {"time", "evening"},
                               {"characters",
                                Json::array({Json::object({{"id", "aoi"},
                                                           {"pose", "立つ"},
                                                           {"expression", "静か"},
                                                           {"facing", "front"},
                                                           {"pos", "right_third"},
                                                           {"scale", 0.9},
                                                           {"tag", nullptr}})})},
                               {"action", "引き戸の前に立つ"},
                               {"emotion", "calm"},
                               {"fx", Json::array()},
                               {"emphasis", 0.4},
                               {"cross", false},
                               {"beat_ids", Json::array({"b1"})},
                               {"lines", Json::array({Json::object({{"beat_id", "b1"}, {"balloon", "speech"}, {"breaks", Json::array({"窓まで描く"})}})})}}),
                 Json::object({{"slot", "p2"},
                               {"shot", "FS"},
                               {"angle", "eye"},
                               {"location_id", "classroom"},
                               {"time", "evening"},
                               {"characters", Json::array()},
                               {"action", "右端まで続く窓枠と下端の机"},
                               {"emotion", "calm"},
                               {"fx", Json::array()},
                               {"emphasis", 0.8},
                               {"cross", false},
                               {"bleed", true},
                               {"beat_ids", Json::array()},
                               {"lines", Json::array()}}),
             })},
        });
        QVERIFY(agent.call("submit_name", Json::array(), Json::object({{"project", "edge.genko"}, {"plan", plan}, {"commit", true}})).ok);

        const Document doc0 = genko::service::load_episode(root / "edge.genko");
        const std::string fid_framed = doc0.page(0).leaf_frames().at(0)->id;
        const std::string fid_bleed = doc0.page(0).leaf_frames().at(1)->id;

        // Check Fix 3 prompt wording on both keepout (p1) and non-keepout (p2) panels.
        const ToolResult req1 =
            agent.call("generation_request", Json::array(), Json::object({{"project", "edge.genko"}, {"page", 1}, {"frame_id", fid_framed}}));
        const ToolResult req2 =
            agent.call("generation_request", Json::array(), Json::object({{"project", "edge.genko"}, {"page", 1}, {"frame_id", fid_bleed}}));
        QVERIFY(req1.ok && req2.ok);
        QVERIFY2(req1.data["request"]["prompt"]["ja"].get<std::string>().find("四辺端まで途切れず描き切る") != std::string::npos,
                 req1.data["request"]["prompt"]["ja"].dump().c_str());
        QVERIFY2(req1.data["request"]["prompt"]["en"].get<std::string>().find("edge-to-edge to all four canvas borders") != std::string::npos,
                 req1.data["request"]["prompt"]["en"].dump().c_str());
        QVERIFY2(req2.data["request"]["prompt"]["en"].get<std::string>().find("edge-to-edge") != std::string::npos,
                 req2.data["request"]["prompt"]["en"].dump().c_str());

        // Panel 1 (framed): left 15% pure white (255), right 85% AI off-white wash (242), PLUS a 16-px premature blank
        // top gap above a vertical door line (`x = 900..916, y = 16..899`).
        const std::string rid1 = req1.data["request"]["id"].get<std::string>();
        render::Image art1 = render::Image::create("L", render::Size{1400, 900}, render::Ink(242));
        art1.paste(render::Ink(255), render::Box{0, 0, 210, 900});    // simulated AI left background cutoff seam (255 vs 242)
        art1.paste(render::Ink(255), render::Box{0, 0, 1400, 16});    // simulated 16-px premature blank top gap
        art1.paste(render::Ink(18), render::Box{900, 16, 918, 900});  // vertical door frame stroke stopping 16 px short of top
        const fs::path f1 = root / "edge.genko" / "studio" / "inbox" / rid1 / "p1.png";
        fs::create_directories(f1.parent_path());
        genko::storage::write_atomic(f1, png_of(art1));

        const ToolResult tk1 = agent.call("take_panel_art", Json::array(),
                                          Json::object({{"project", "edge.genko"},
                                                        {"request_id", rid1},
                                                        {"image", Json::object({{"file", "studio/inbox/" + rid1 + "/p1.png"}, {"origin", kAgentOrigin}})},
                                                        {"crop01", "auto"},
                                                        {"upscale", false}}));
        QVERIFY2(tk1.ok, tk1.to_dict().dump().c_str());
        bool saw_edge_trim = false;
        for (const Json& s : tk1.data["steps"]) {
            if (s.value("step", std::string()) == "edge_trim") saw_edge_trim = true;
        }
        QVERIFY2(saw_edge_trim, tk1.data["steps"].dump().c_str());

        // Panel 2 (bleed): horizontal window sill (`y = 400..424`) reaching all the way to `x = 1599`, plus bottom prop (`y = 860..898`).
        const std::string rid2 = req2.data["request"]["id"].get<std::string>();
        render::Image art2 = render::Image::create("L", render::Size{1600, 900}, render::Ink(243));
        art2.paste(render::Ink(16), render::Box{200, 400, 1600, 424});  // line extending all the way to the right edge
        art2.paste(render::Ink(16), render::Box{450, 860, 1150, 898});  // bottom prop near trim edge
        const fs::path f2 = root / "edge.genko" / "studio" / "inbox" / rid2 / "p2.png";
        fs::create_directories(f2.parent_path());
        genko::storage::write_atomic(f2, png_of(art2));

        const ToolResult tk2 = agent.call("take_panel_art", Json::array(),
                                          Json::object({{"project", "edge.genko"},
                                                        {"request_id", rid2},
                                                        {"image", Json::object({{"file", "studio/inbox/" + rid2 + "/p2.png"}, {"origin", kAgentOrigin}})},
                                                        {"crop01", "auto"},
                                                        {"upscale", false}}));
        QVERIFY2(tk2.ok, tk2.to_dict().dump().c_str());

        // Render via `formats::trimmed` (used by `export_sns` / `export_webtoon`):
        // 1) Verify off-white 242 background in Panel 1 leveled cleanly to pure 255 white (matching the 255 left strip!).
        // 2) Verify the horizontal window sill in bleed Panel 2 reaches the very right pixel column (`trimmed.width() - 1`)!
        const Document doc_done = genko::service::load_episode(root / "edge.genko");
        const render::Image trimmed_img = genko::formats::trimmed(doc_done.page(0), doc_done, 100).convert("L");
        // Sample inside Panel 1 across the former 255-vs-242 seam (around y = 25% of trimmed page, x = 18% vs x = 35%):
        const int y_p1 = trimmed_img.height() / 4;
        const double left_paper = trimmed_img.getpixel(trimmed_img.width() * 18 / 100, y_p1)[0];
        const double mid_paper = trimmed_img.getpixel(trimmed_img.width() * 35 / 100, y_p1)[0];
        QCOMPARE(left_paper, 255.0);
        QCOMPARE(mid_paper, 255.0);

        // Verify dark window sill reaches the rightmost column (`x = trimmed_img.width() - 2`) in the bottom bleed half!
        int right_edge_dark = 0;
        for (int y = trimmed_img.height() / 2; y < trimmed_img.height(); ++y) {
            if (trimmed_img.getpixel(trimmed_img.width() - 2, y)[0] < 80.0) ++right_edge_dark;
        }
        QVERIFY2(right_edge_dark >= 3, "Bleed panel stroke must reach 100% to the right trim edge without a 3mm white margin cutoff!");
    }

    void testModernShortTailOffpanelInwardAndRoundDottedWhisper() {
        // 1. Distant speaker tail is clamped to a crisp modern 3.8..5.8 mm short pointer (never a 20+ mm harpoon).
        const genko::service::Box balloon_box{50.0, 60.0, 26.0, 42.0};
        const genko::service::Box distant_head{145.0, 58.0, 22.0, 26.0};
        const auto distant_tip = genko::service::letter::tail_to(balloon_box, distant_head, "speech");
        QVERIFY(distant_tip.has_value());
        const double sx = balloon_box[0] + balloon_box[2] * 0.5;
        const double sy = balloon_box[1] + balloon_box[3] * 0.5;
        const double dx = (*distant_tip)[0] - sx;
        const double dy = (*distant_tip)[1] - sy;
        const double tip_dist = std::hypot(dx, dy);
        const double ux = dx / tip_dist;
        const double uy = dy / tip_dist;
        const double edge_r = 1.0 / std::hypot(ux / (balloon_box[2] * 0.5), uy / (balloon_box[3] * 0.5));
        const double protrusion_mm = tip_dist - edge_r;
        QVERIFY2(protrusion_mm >= 3.7 && protrusion_mm <= 5.8,
                 qPrintable(QStringLiteral("Expected modern short pointer 3.7..5.8 mm, got %1 mm").arg(protrusion_mm)));

        // 2. Studio lettering:
        //    - Off-panel speaker (`aoi` not in `panel.characters` while `minato` is on-panel) receives an `inward` (裏ツノ) tail clear of text.
        //    - Single-column `whisper` ("……ほんとうに？") gets `dash_style: "dots"`, `border_mm: 0.24`, and plump aspect ratio `w/h >= 0.44`.
        const Json plan = Json::parse(R"({
            "page": 1,
            "tiers": [{"h": 1.0, "cols": [{"slot": "p1", "w": 1.0, "rows": null}]}],
            "panels": [{
                "slot": "p1",
                "shot": "MS",
                "characters": [{"id": "minato", "pos": "center"}],
                "lines": [
                    {"beat_id": "b1", "balloon": "speech", "breaks": ["……っ", "ひとりで", "抱えるなよ"]},
                    {"beat_id": "b2", "balloon": "whisper", "breaks": ["……ほんとうに？"]}
                ]
            }]
        })");
        const Json bible = Json::parse(R"({
            "characters": [{"id": "minato", "name": "湊"}, {"id": "aoi", "name": "葵"}]
        })");
        Document doc = genko::core::new_episode("ModernTailWhisper", Num(1), 1, genko::core::PageSpec::a4_mono());
        genko::service::Work work{doc, Json::array()};
        const auto compiled = genko::service::layout::apply_layout(work, Json(1), plan, "ai:test");
        const auto [placements, issues] =
            genko::service::letter::place_page(plan, compiled, bible, Json{{"b1", "aoi"}, {"b2", "minato"}});
        QCOMPARE(placements.size(), std::size_t{2});

        // Off-panel Aoi line has an automatic `inward` notch tail!
        const auto& offpanel_line = placements[0];
        QVERIFY2(offpanel_line.tails.has_value() && offpanel_line.tails->is_array() && !offpanel_line.tails->empty(),
                 "Off-panel speaker should receive an inward tail!");
        QCOMPARE((*offpanel_line.tails)[0].value("kind", std::string()), std::string("inward"));

        // Single-column whisper has `dash_style: "dots"` and plump ratio `w / h >= 0.44` (not 0.25 cucumber!).
        const auto& whisper_line = placements[1];
        QVERIFY(whisper_line.style.has_value());
        QCOMPARE(whisper_line.style->value("dash_style", std::string()), std::string("dots"));
        QVERIFY2(whisper_line.w_mm / whisper_line.h_mm >= 0.44,
                 qPrintable(QStringLiteral("1-column whisper must be plump (>= 0.44), got %1 (%2 x %3)")
                                .arg(whisper_line.w_mm / whisper_line.h_mm)
                                .arg(whisper_line.w_mm)
                                .arg(whisper_line.h_mm)));

        work.apply(genko::service::letter::placements_to_ops(Json(1), placements, compiled), "ai:test");
        // Verify 0 `inward_tail_hits_text` or `balloon_text_overflow` warnings, and verify discrete round dots render on whisper!
        const auto page_issues = genko::formats::checks::page_issues(work.doc, work.doc.page(0));
        for (const Json& iss : page_issues) {
            const std::string code = iss.value("code", std::string());
            QVERIFY2(code != "inward_tail_hits_text" && code != "balloon_text_overflow" && code != "tail_hidden",
                     iss.dump().c_str());
        }

        // Render the whisper balloon region at 300 dpi and confirm alternating dark dots & pure white gaps along its top/left rim.
        const render::Image rendered = render::render_page(work.doc.page(0), 300, {}, &work.doc).image.convert("L");
        const auto mm_to_px = [](double mm) { return static_cast<int>(std::lround(mm / 25.4 * 300.0)); };
        const int wx0 = std::max(0, mm_to_px(whisper_line.x_mm) - 4);
        const int wx1 = std::min(rendered.width(), mm_to_px(whisper_line.x_mm + whisper_line.w_mm) + 4);
        const int wy_mid = std::clamp(mm_to_px(whisper_line.y_mm + whisper_line.h_mm * 0.5), 10, rendered.height() - 10);
        // Walk vertically along a thin strip containing the left oval flank (`wx0 .. wx0 + 18`) over `±8 mm` around `wy_mid`
        // and count transitions between dark dot pixels (`< 120`) and pure white gap rows (`> 245`).
        int dot_runs = 0;
        bool in_dot = false;
        const int y_span = mm_to_px(10.0);
        for (int y = std::max(0, wy_mid - y_span); y < std::min(rendered.height(), wy_mid + y_span); ++y) {
            double darkest = 255.0;
            for (int x = wx0; x < std::min(wx1, wx0 + 22); ++x) {
                darkest = std::min(darkest, rendered.getpixel(x, y)[0]);
            }
            if (darkest < 120.0 && !in_dot) {
                in_dot = true;
                ++dot_runs;
            } else if (darkest > 245.0) {
                in_dot = false;
            }
        }
        QVERIFY2(dot_runs >= 6, qPrintable(QStringLiteral("Expected >= 6 discrete round dots along whisper flank, got %1").arg(dot_runs)));

        // 3. Verify `auto_fit: true` rescues a barely-protruding 0.45 mm tail nub out to ~4.4 mm so it never disappears.
        const std::string whisper_id = work.doc.story[1].id;
        const double w_cy = work.doc.story[1].y_mm.value() + work.doc.story[1].h_mm.value() * 0.5;
        const double w_left = work.doc.story[1].x_mm.value();
        // Set a tiny 0.4 mm nub on the left edge, then run edit_line with auto_fit: true.
        work.doc = genko::service::bus()
                       .apply(work.doc,
                              Json::array({Json{{"op", "move_line"}, {"id", whisper_id}, {"tail", Json::array({w_left - 0.4, w_cy})}},
                                           Json{{"op", "edit_line"}, {"id", whisper_id}, {"auto_fit", true}}}),
                              genko::core::Actor("human:author"))
                       .doc;
        QVERIFY(work.doc.story[1].tail.has_value());
        const double rescued_protrusion = work.doc.story[1].x_mm.value() - work.doc.story[1].tail->x.value();
        QVERIFY2(rescued_protrusion >= 3.8,
                 qPrintable(QStringLiteral("Expected rescued tail protrusion >= 3.8 mm, got %1 mm").arg(rescued_protrusion)));
    }
};

QTEST_MAIN(TestP0P2Upgrades)
#include "test_p0_p2_upgrades.moc"
