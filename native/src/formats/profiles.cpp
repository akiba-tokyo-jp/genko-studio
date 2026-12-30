// Screen outputs (Python's genko/profiles.py): webtoon strips and SNS pictures, in colour or grey, never screened.
// The pages are trimmed (the bleed cut off), drawn without the monochrome print finish (no dots: tones are flat grey)
// and tagged sRGB.

#include <algorithm>
#include <map>

#include "core/error.hpp"
#include "core/pyconv.hpp"
#include "core/pynum.hpp"
#include "formats/export.hpp"
#include "formats/file_xmp.hpp"
#include "formats/output.hpp"
#include "formats/pillow_save.hpp"
#include "render/colour.hpp"
#include "render/page.hpp"

namespace genko::formats {

using render::Image;

namespace {

// profiles._save: the picture as RGB, at path with the suffix .jpg (fmt "jpeg": quality, optimized) or .png
// (optimized), with the sRGB profile (made anew for each file, as Python's _srgb is).
// (PC4 F-b, file-info@1: `xmp`, the book's File Info, in each file — none for a book with none: the files as before)
fs::path save(detail::Output& output, const Image& image, const fs::path& path, std::string_view fmt, int quality,
              const std::optional<std::string>& xmp = std::nullopt) {
    const std::string icc = render::colour::srgb_icc();
    const Image rgb = image.mode() == "RGB" ? image : image.convert("RGB");
    if (fmt == "jpeg") {
        const fs::path file = detail::with_suffix(path, ".jpg");
        std::string bytes = jpeg_bytes(rgb, JpegSave{quality, true, icc});
        output.put(file, xmp ? jpeg_with_xmp(std::move(bytes), *xmp) : bytes);
        return file;
    }
    const fs::path file = detail::with_suffix(path, ".png");
    std::string bytes = png_bytes(rgb, PngSave{std::nullopt, icc, true});
    output.put(file, xmp ? png_with_xmp(std::move(bytes), *xmp) : bytes);
    return file;
}

// profiles._dpi_for_width
int dpi_for_width(const core::Page& page, int width_px) {
    const double trim_w = page.spec.trim_size().first.value();
    return static_cast<int>(std::max<std::int64_t>(36, core::py_round_int(width_px / (trim_w / 25.4))));
}

// Screen export render options: keep halftone dot screening off (`dots = false` -> moire-free flat greys / grayscale),
// while enabling monochrome placed-art paper-white leveling (`finish = true`) on monochrome Studio / placed-finish pages
// so off-white AI background washes (235..254) level cleanly into pure #FFFFFF paper without visible rectangular seams.
render::RenderOptions screen_render_options(const core::Page& page, const core::Document& episode) {
    render::RenderOptions options;
    options.mode = "print";
    options.dots = false;
    const bool mono_studio_art =
        page.spec.expression != "color" &&
        (core::py_truthy(episode.studio) ||
         std::any_of(page.layers.begin(), page.layers.end(), [](const core::Layer& l) {
             return l.kind == core::LayerKind::Placed && l.finish && core::py_truthy(*l.finish);
         }));
    options.finish = mono_studio_art;
    return options;
}

}  // namespace

Image trimmed(const core::Page& page, const core::Document& episode, int dpi) {
    const render::RenderOptions options = screen_render_options(page, episode);
    const Image image = render::render_page(page, dpi, options, &episode).image;
    const core::Rect trim = page.trim_rect_mm();
    // (the user's decision 15: an edge at the paper's own, 0 mm — the Webtoon type —, at 0, as crop_to cuts)
    const int x0 = render::edge_px(trim.x.value(), dpi);
    const int y0 = render::edge_px(trim.y.value(), dpi);
    return image.crop(render::Box{x0, y0, x0 + render::mm_to_px(trim.width.value(), dpi), y0 + render::mm_to_px(trim.height.value(), dpi)});
}

std::vector<fs::path> export_webtoon(const core::Document& episode, const fs::path& dest, int width_px, int max_height, int gap_px,
                                     std::string_view fmt, int quality) {
    detail::make_dirs(dest);
    // heights first (each page drawn once, at its own scale), then the strip cut into slices
    std::vector<std::int64_t> heights;
    for (const auto& page : episode.pages) {
        const auto [trim_w, trim_h] = page->spec.trim_size();
        heights.push_back(core::py_round_int((core::Num(width_px) * trim_h / trim_w).value()));
    }
    std::vector<std::int64_t> tops;
    std::int64_t y = 0;
    for (const std::int64_t h : heights) {
        tops.push_back(y);
        y += h + gap_px;
    }
    const std::int64_t total = heights.empty() ? 0 : y - gap_px;
    // (no slice a pixel high: Python's first slice fails as Pillow does — Image.new, or saving a picture of no rows)
    if (max_height < 0 && total > 0) throw core::PyValueError("Width and height must be >= 0");
    if (max_height == 0 && total > 0) throw core::PyValueError("cannot write empty image");
    detail::Output output;
    std::vector<fs::path> written;
    const std::optional<std::string> xmp = book_xmp(episode);
    std::map<std::size_t, Image> cache;
    std::int64_t start = 0;
    while (start < total) {
        const std::int64_t end = std::min<std::int64_t>(total, start + max_height);
        Image slice = Image::create("RGB", render::Size{width_px, static_cast<int>(end - start)}, render::Ink{255, 255, 255});
        for (std::size_t i = 0; i < heights.size(); ++i) {
            if (tops[i] >= end || tops[i] + heights[i] <= start) continue;
            if (!cache.contains(i)) {
                const core::Page& page = *episode.pages[i];
                cache[i] = trimmed(page, episode, dpi_for_width(page, width_px))
                               .resize(render::Size{width_px, static_cast<int>(heights[i])}, render::Resample::Lanczos);
            }
            slice.paste(cache[i], render::Point{0, static_cast<int>(tops[i] - start)});
        }
        for (auto it = cache.begin(); it != cache.end();) {  // pages fully above the next slice are no longer needed
            it = tops[it->first] + heights[it->first] <= end ? cache.erase(it) : std::next(it);
        }
        written.push_back(save(output, slice, detail::join(dest, detail::padded(core::Num(static_cast<std::int64_t>(written.size()) + 1), 3)), fmt, quality, xmp));
        start = end;
    }
    output.commit();
    return written;
}

std::vector<fs::path> export_sns(const core::Document& episode, const fs::path& dest, int long_edge, std::string_view fmt, int quality,
                                 bool spreads) {
    detail::make_dirs(dest);
    detail::Output output;
    std::vector<fs::path> written;
    const std::optional<std::string> xmp = book_xmp(episode);
    for (const auto& page : episode.pages) {
        const auto [trim_w, trim_h] = page->spec.trim_size();
        const double longest = std::max(trim_w.value(), trim_h.value());
        const int dpi = static_cast<int>(std::max<std::int64_t>(36, core::py_round_int(long_edge / (longest / 25.4))));
        Image image = trimmed(*page, episode, dpi);
        image.thumbnail(render::Size{long_edge, long_edge}, render::Resample::Lanczos);
        written.push_back(save(output, image, detail::join(dest, stem(episode) + "_p" + detail::padded(page->index, 3)), fmt, quality, xmp));
    }
    if (spreads) {
        std::vector<core::Num> done;
        const auto seen = [&](const core::Num& n) { return std::any_of(done.begin(), done.end(), [&](const core::Num& d) { return d == n; }); };
        for (const auto& page : episode.pages) {
            if (!page->spread_with || !page->spread_with->truthy() || seen(page->index)) continue;
            const core::Num partner = *page->spread_with;
            done.push_back(page->index);
            done.push_back(partner);
            core::Num first = page->index, second = partner;
            if (second.value() < first.value()) std::swap(first, second);  // sorted((page.index, partner))
            const int dpi = static_cast<int>(
                std::max<std::int64_t>(36, core::py_round_int(long_edge / (2 * page->spec.trim_size().first.value() / 25.4))));
            const render::RenderOptions options = screen_render_options(*page, episode);
            Image image = render::render_spread(episode, first, second, dpi, options, true);
            image.thumbnail(render::Size{long_edge, long_edge}, render::Resample::Lanczos);
            written.push_back(save(output, image,
                                   detail::join(dest, stem(episode) + "_spread_" + detail::padded(first, 3) + "-" + detail::padded(second, 3)), fmt,
                                   quality, xmp));
        }
        // P1: When `spreads` is requested on an SNS/X manga that has no explicit `spread_with` pages (e.g. a 2-page or
        // 4-page X post), pair consecutive story pages in reading order (`binding == Right`: first page on RIGHT,
        // second page on LEFT; `binding == Left`: first page on LEFT, second page on RIGHT) with a subtle center divider.
        if (done.empty() && episode.pages.size() >= 2) {
            const bool rtl = (episode.binding == core::Binding::Right);
            for (std::size_t i = 0; i + 1 < episode.pages.size(); i += 2) {
                const core::Page& first_pg = *episode.pages[i];
                const core::Page& second_pg = *episode.pages[i + 1];
                const core::Page& left_pg = rtl ? second_pg : first_pg;
                const core::Page& right_pg = rtl ? first_pg : second_pg;
                const double pair_w = left_pg.spec.trim_size().first.value() + right_pg.spec.trim_size().first.value();
                const double pair_h = std::max(left_pg.spec.trim_size().second.value(), right_pg.spec.trim_size().second.value());
                const double longest = std::max(pair_w, pair_h);
                const int dpi = static_cast<int>(std::max<std::int64_t>(36, core::py_round_int(long_edge / (longest / 25.4))));
                const Image left_img = trimmed(left_pg, episode, dpi);
                const Image right_img = trimmed(right_pg, episode, dpi);
                constexpr int kDividerPx = 2;
                Image pair = Image::create("RGB",
                                           render::Size{left_img.width() + kDividerPx + right_img.width(),
                                                        std::max(left_img.height(), right_img.height())},
                                           render::Ink{255, 255, 255});
                pair.paste(left_img, render::Point{0, 0});
                pair.paste(render::Ink{216, 216, 216}, render::Box{left_img.width(), 0, left_img.width() + kDividerPx, pair.height()});
                pair.paste(right_img, render::Point{left_img.width() + kDividerPx, 0});
                pair.thumbnail(render::Size{long_edge, long_edge}, render::Resample::Lanczos);
                written.push_back(save(
                    output, pair,
                    detail::join(dest, stem(episode) + "_spread_" + detail::padded(first_pg.index, 3) + "-" + detail::padded(second_pg.index, 3)),
                    fmt, quality, xmp));
            }
        }
    }
    output.commit();
    return written;
}

}  // namespace genko::formats
