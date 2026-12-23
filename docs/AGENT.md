# AGENT.md — Genko for generative AI

Drive Genko **headless**. Do not open the GUI. Stdout is JSON. No display needed.

## Loop

1. `inspect` for compact state (no stroke coordinates)
2. `render` or `GET /v1/pages/{n}.png?mode=name` to **see** the page
3. `apply` ops (`--dry-run` to preview)
4. Repeat
5. `export --format png|tiff|pdf|strip|psd|epub` with print mode (name/draft never included)

## Contract

- Project = folder with `project.json`
- `name_ok` before ink strokes / flood_fill / lt_convert to ink (lines on the name and draft layers, which never print, can be drawn before it: an agent draws the name's rough there as lines)
- mm coordinates, page index 1-based
- Failed apply is transactional (nothing from that request is kept)
- `project.lock` while `apply` runs (stale after 15 minutes)
- `put_raster` is the image-generation boundary. Genko does not invent pixels.
- `inspect --stroke ID` returns one polyline. Compact inspect still omits all points.
- Spread: `GET /v1/spreads/{left}-{right}.png`

## CLI

```bash
genko new ./demo.genko --title 試作 --pages 8
genko new ./demo.genko --b4 --preset shueisha
genko inspect ./demo.genko
genko inspect ./demo.genko --full
genko apply ./demo.genko ops.json
genko apply ./demo.genko ops.json --dry-run
genko render ./demo.genko --page 1 --mode name --out p1.png
genko export ./demo.genko ./out --format tiff --json
genko schema
genko apply ./demo.genko ops.json --agent ai:myagent
genko serve --root ./manga --port 8765   # HTTP needs a token: genko token add --actor ai:myagent
```

Ops include: split/merge/resize/set_frame, add/edit/delete/move_line, name_ok, advance, add/delete/edit/simplify_stroke, put_raster, flood_fill, add/delete_tone, add_effect, add_prim3d, set_ruler, lt_convert, add/set_ticket, page CRUD, set_meta/bible/spread/autosave, undo.

## Project format (v4)

`project.json` holds decisions only (version 4, `revision` +1 per save; docs/cpp-migration/schema-v4.md). Raster bytes, strokes and the states the journal points at live in `assets/ab/<sha256>` and are never rewritten. Every save is a transaction in `studio/journal.jsonl`, so:

```bash
genko undo ./demo.genko --as ai:myagent     # only your own latest change (--force for others)
genko redo ./demo.genko --as ai:myagent
genko apply ./demo.genko ops.json --agent ai:myagent --expect-revision 12   # fail if someone saved since
genko doctor ./demo.genko                   # missing assets, font, long paths
genko gc ./demo.genko --dry-run             # unreferenced assets (--legacy removes the v2 pages/ folder)
genko migrate ./old.genko ./new.genko       # a v1–v3 book converted into a new folder (the old one left as it is)
```

Files written by a newer Genko are refused; a v1–v3 book is read, but written only after `genko migrate` (a command that would write it exits 3 with `needs_migration`). Pages have stable ids; page locks follow the page. Spreads follow the binding: in a right-bound book the even page is on the right. `add_stroke{space:"spread"}` takes x from the spread's left edge. Studio projects are `strict_gates`: printed layers change only after `name_ok` (a layer set `exportable: false` can be drawn before it, as a trial, and turned printing once the name is approved), `add_line` with a frame needs coordinates, and spreads must face.

## Actors

Always name yourself: `--agent ai:<name>` on the CLI, a token per actor over HTTP. `ai:*` actors cannot approve (`name_ok`), cannot unlock or take over a person's page lock, and cannot lock a page in someone else's name. In a studio project (has `studio/`), an unnamed CLI call is `legacy:unknown` and cannot approve either.

## HTTP

Every route except `/health` needs `Authorization: Bearer <token>` (create one with `genko token add --actor ai:<name>`; tokens live in the user config dir, `GENKO_CONFIG_DIR` overrides it). Bodies must be `Content-Type: application/json`. Paths are relative to `--root` (absolute paths must be inside it). Browser origins are refused unless allowed with `--allow-origin`.


`GET /health`  
`GET /schema`  
`GET /openapi.json`  
`GET /v1/inspect?path=&full=0`  
`GET /v1/pages/{n}.png?path=&mode=name|proof|print`  
`GET /v1/jobs/{id}`  
`POST /v1/new`  
`POST /v1/apply` `{"path","ops","dry_run?"}` → `{ok, applied, snapshot, job_id}`  
`POST /v1/export`

Locked writer → HTTP 409.

## Human

`genko app [PROJECT]` (or `genko` alone). Without a project a start screen lists recent manuscripts and makes new ones (title, pages, paper: B4 / A4 / webtoon, binding, folder).

- Layout: pages on the left, the page in the middle, panels on the right as tabs (承認箱, コマ, 台詞, レイヤー, ライブラリ; the パネル menu shows hidden ones). It fits a 1280×720 screen (the tall panel view scrolls). The status bar shows the page, its stage, the selected panel, whether changes are saved, who you are, the process counts and the zoom.
- The page is shown as Genko renders it (name render before the name approval, proof after: placed art, tones, vertical lettering), re-rendered at the zoom's resolution. It opens fitted to the view. Ctrl+0 fits, Ctrl+1 is paper size, Ctrl+wheel / pinch / Ctrl+± zoom, the wheel or two fingers scroll, Space+drag or the middle button pan.
- Tools: 選択 (V: click a panel to select it, drag a balloon to move it, drag the paper to move the view), ペン (B) and 消しゴム (E) draw on the name layer before the name approval and on ink after. Right-click a panel for split / merge.
- Every change is an op applied in memory as `human:<name>` (`$GENKO_USER`, else the login name) and shown at once. Changes are written after a second without edits, on a page switch, right after an approval and on close. When an agent commits in between (the window watches project.json), the window reloads and replays its own pending ops on top; ops that no longer apply are listed instead of overwriting the agent's change. Ctrl+Z undoes (pending edits in memory, or your own last saved change through the journal); Ctrl+Shift+Z / Ctrl+Y redoes. Deleting a page asks first. Error messages are in plain Japanese.
- Approval box: the agent's requests and questions. Selecting one moves the page to it. Look at the preview, or 大きく見る (a zoomable viewer; ← → between the request's pages; sheet candidates side by side), then approve it or send it back with a reason. There is no bulk approval. Sending back becomes an instruction the agent sees in `next` (a page fix for a name, panel fixes for art, a rejected sheet with a note, a reply to a question). The export request opens the export dialog in official mode.
- Panel view: click a panel on the page. Show it as printed, as a proof, compared with the name, or the source image of a candidate; 大きく見る and 候補を並べて比べる open the viewer. Candidates show their score and provenance (tool, model, the prompt actually used); adopt one; send an instruction (pinned on the panel and sent to the agent as a fix); draw regions (顔, 人物, 空けておく) that the agent may not change.
- 書き出し… (Ctrl+E): PDF, TIFF, PNG, PSD, 入稿セット, 縦読み (webtoon), SNS, EPUB, つなげた 1 枚, with the options of each format. Any format can be written freely; "正式な書き出し" (pdf / tiff / png / webtoon / sns) runs the preflight and records the export approval.
- Library: characters (approved sheet and face, the look and `tokens_en`) and locations with their references.
- The manual checklist is `docs/GUI_CHECKLIST.md`.
- review.html (written by the agent's `review_page`) is for looking, also on a phone; it points to the app for decisions and keeps the equivalent commands folded. `--as` is optional on the human commands (default `human:$GENKO_USER` or the login name).

## Studio: write the name through MCP

Genko does not call any LLM or image model. You (the agent) write the bible, the script and one name plan per page; Genko checks them, splits the panels, letters vertical balloons and returns a preview image. Only a human can approve.

Connect (same machine, stdio). Hermes Agent `~/.hermes/config.yaml`:

```yaml
mcp_servers:
  genko:
    command: "genko"
    args: ["mcp", "--root", "/home/you/manga", "--agent", "ai:hermes"]
```

`genko mcp` is part of `genko`; nothing else is installed. The skill for Hermes is `integrations/hermes/genko-manga/SKILL.md`.

Tools: `projects`, `create_project` (`autonomy: "gated" | "review_at_end"`), `status`, `next`, `inspect` (bible / script / page / panel / studio / schemas / rules / snapshot), `render` (a page, one panel with `frame_id`, or `kind` compare / grid01 / guides), `import_image`, `set_bible`, `set_script`, `submit_name` (`auto_rough`), `layout_ideas` (a batch of layout ideas for a page; reads only), `figure_poses`, `apply_ops` (allow-listed ops only), `record_review`, `request_approval` (gate name / art / sheet / export), `tickets`, `generation_request`, `page_requests`, `import_images`, `candidates`, `review_candidates`, `adopt` (`above_frames`, `clip_to`), `take_panel_art`, `take_page_art`, `derive` (`lineart` / `cutout`), `upscale` (`genko` / `genko_manga`), `request_fix`, `report_regions` (`"auto"` supported), `finish_page` (`move_misread`, `skip_art_fx`), `preflight`, `export_proof`, `review_page`, `ask_human`. Resources: `genko://guide/skill`, `genko://guide/manga-rules`, `genko://ops` (the ops `apply_ops` accepts).

- Writing tools default to `commit: false`: they return `issues` (`{code, severity, path, message, hint}`, `path` is a JSON pointer into your input) and a preview. Fix what `path` points at, then send `commit: true`.
- Name plan tiers run top to bottom; the cols inside a tier are listed right to left.
- Lay a page out by its beats, not by a template name (the templates are examples): the heaviest beat gets the largest
  panel (3 to 6 tenths of the basic frame), the reveal opens an even page (the turn), the eye enters top right and
  leaves bottom left, and a page does not repeat its neighbours' tiers. Slants for motion, bleeds for scale, insets for
  a reaction in the same moment, overflow for force, no border for memories and quiet, wide gaps for time passing.
  The rules (`inspect target=rules`, "コマ割りの緩急") say it in full.
- Everything the agent writes lives in project.json (M3): the bible (`episode.bible` + `studio.bible_doc`), the script (`studio.script`), each page's name plan and self-checks (`page.plan`), each panel's brief, candidates and adoption (`frame.panel`), and tickets. Projects from M0 with `studio/drafts/` are moved in with `genko studio adopt-drafts PROJECT`.

The same tools from the shell (project is a path):

```bash
genko studio init demo.genko --pages 8 --title 試作
genko studio set-bible demo.genko bible.json --commit
genko studio set-script demo.genko script.json --commit
genko studio submit-name demo.genko p001.json --commit
genko studio next demo.genko
genko studio layout-ideas demo.genko --page 2 --panels 4 --preset action --focus 1 --seed km-00000000000000a2 --plan p002.json
```

### Layout ideas and the layout keys (komawari@1, SPEC LAYOUT-01)

- `layout_ideas {project, page, panels | min_panels+max_panels, min_tiers, max_tiers, preset (talk | standard | action |
  showcase), knobs {slant, bleed, split, big, overlap, overflow, frameless: 0..1}, seed, count (default 12, up to 48),
  base (an idea's skeleton) | base_page: true, variation (0..1, default 0.3), focus (the panel to make the largest),
  plan (your draft name plan)}` reads the book and changes nothing. The same arguments and seed give the same batch.
  It returns `{page, request, seed, ideas: [{skeleton {tiers, insets?, panels}, summary, panels, pattern, largest,
  reading_order, like_pages, plan?}], tried, dropped, around, name_approved}`. `like_pages`: the neighbouring pages the
  idea is alike to (it would make `layout_repeats` likelier). Given `plan`, each idea carries `plan`, the draft with the
  idea's layout put in (template null, tiers and insets, each panel's bleed / border_mm / overflow, slant null; the
  draft's panels whose slot the idea has not are left out and listed in `plan_dropped`, warning
  `plan_panels_dropped`), ready for `submit_name`; without a count of panels the ideas have exactly the plan's panels. A page a person approved gets the
  warning `name_approved` (submit_name refuses it).
- Layout keys of name_plan@1 (all optional; a plan without them is kept and hashed as before): each tier, col and row
  `gap_mm` (the gap after it, 0–100) and `tilt_mm` (the slant of the border after it, −80–80; a horizontal border's
  right end lower, a vertical border's bottom end further right, is positive); panels `border_mm` (0–5, 0 frameless)
  and `overflow` (true: the art is not clipped by the border); the plan's `insets: [{slot, on, rect: [x, y, w, h]}]`
  (in the basic frame, 0..1; inside `on` an inset, across a border an overlap; counted among the 8 panels).
- submit_name warns (never stops) of a dull layout after its other issues: `layout_repeats` (three pages running alike:
  change this page's tiers, where the large panel is, how many panels), `layout_flat` (3 panels or more, the largest
  under 1.5 times the smallest: make the heaviest beat large), `reveal_beat_small` (the reveal beat's panel under 3
  tenths of the frame: make it the large panel, or bleed it), `book_without_accent` (4 pages or more with panels and no
  slant nor bleed anywhere).

Human only:

```bash
genko studio review demo.genko --out review.html            # previews, briefs, approve commands
genko studio approve demo.genko name --pages 1-4
genko studio approve demo.genko sheet --character hina --candidate c1
genko studio approve demo.genko art --pages 1
genko studio revoke demo.genko name --pages 2 --reason "コマ割りを変える"
genko studio comment demo.genko --page 2 "2コマ目の台詞を減らして"
genko studio comment demo.genko --page 2 --frame FRAME_ID "空をもっと暗く"
```

## Art: requests, imports, finishing and export (M3–M4)

`take_panel_art {project, request_id, image: {file|asset, origin}, regions?, upscale (default true), method}` takes one
picture for one panel in one call: import, adopt, enlarge and adopt again when the book's dpi needs it, report regions.
It returns `steps`, `candidate_id`, `adopted`, `upscaled` and the dpi, or `stopped_at` with the failing step's issues.
Reviews (`review_candidates`) and the person's approvals stay separate. A request's `files.references` are in order of
need (faces, sheets, the style sample, the panel before, props, places): an image tool that takes fewer uses the first.

Style from the manga style catalog (L1): `style_catalog` (no arguments: the genres; `style_id`: a branch with its words
and `children`; `project` alone: the book's style and `newer` when the site has a newer version) and
`use_style {project, style_id|null, commit}` copy a branch into the book (`studio.style.catalog`: id, path, words
ja/en/tags, avoid, the sample as an asset, version) with the op `set_style_catalog`. Requests then start with the
style's words, add its avoid, carry `refs/style_catalog.png` and `style {catalog_id, version, title}`. A black-and-white
style is not used on colour pages (a note instead). After the pilot page fixed the style only a person changes it.
The site's 「この絵柄を使う」 opens `genko://use-style?id=…`: `genko app <link>` hands it to the open Genko
(`genko register-links` tells Windows/Linux that such links open Genko). GENKO_STYLE_CATALOG changes the address,
GENKO_STYLE_CATALOG_TOKEN is sent as a bearer token.

Genko makes no images. It writes a generation request, the agent generates with its own image tool, and Genko takes the result back as candidates.

1. `next` gives the work in order: `make_sheet` → (person approves the sheet) → `gen_panel` → `import_pending` → `review_candidates` → `fix_panel` → `report_regions` → (person approves the art) → `upscale_panel` → `finish_page` → (person exports). Items another agent claimed (`next claim=true`, 10-minute lease) and items parked by `ask_human` show as blocked.
2. `generation_request {page, frame_id}` (or `character_id` for a sheet, `location_id` for a background reference; `mode: edit|inpaint|upscale` with `parent`) → `studio/requests/<id>/request.json` with sizes (`suggested_px` ≈ 1 MP in multiples of 64, `tool_sizes` from `tools.json`, `print_px`), a prompt draft (`ja`, `en`, `tags`; character `tokens_en` as written), `avoid`, `keepout` (balloon areas, 0..1), `figures`, and files: `guides/composition.png`, `guides/pose.png`, `guides/keepout.png`, `refs/*` (approved sheets and faces, location images), `source.png`/`mask.png` for fixes. Same content → same id. A panel with 3D figures, heads or hands also gets `guides/figures.png` (the figures as smooth shaded meshes on black, a material colour per person: the control image of a 3D-mesh pose control) and `guides/regions.png` (a solid colour per person, black elsewhere: a regional control), named in `files.figures`, `files.regions`, `files.image_order` (figures first) and `request.control` (`px`: the output size, exactly the guides' size), with the first note saying how to use them (SPEC FIGURE-03, below).
3. Save the generated images in `studio/inbox/<id>/` (or upload with `POST /v1/assets?path=PROJECT`, body = the image) and call `import_images {request_id, images: [{file | asset, origin: {kind, tool_id, model, prompt, params, refs_used}}]}`. Only the inbox and uploaded assets are read; 30 MB / 64 MP per image; the same image twice adds nothing. Each candidate gets `metrics` (aspect error, how busy the balloon areas are, brightness, edge overlap with the pose guide; lower `rank` is better).
4. `candidates`, `render kind=compare` (the candidate with the name in red), `review_candidates`, then `adopt`. `report_regions` (faces and people, `box01` in the adopted image or `rect_mm`) feeds the balloon pass.
5. After the person approves the art: `finish_page` (moves balloons off reported faces, turns `panel.fx` into effects, advances to finish). `preflight` lists what blocks the export; `export_proof` writes a 150 dpi proof with a 校正 watermark into `studio/proofs/`.

Rules:

- The image is kept as its asset and resampled from the source at print time into its placement, then clipped to its panel (`bleed` panels extend to the paper edge on their outer sides). A generated image covers the panel plus the request's 3 mm pad. Gutters stay white.
- Art (`to: art|bg`) needs the page's name approved; `to: draft` never prints, and for an agent it also waits for the name: before the name is approved an agent puts no picture on the name or draft layer, nor on a layer set `exportable: false` (`place_asset`, `adopt`, `take_panel_art`, `stamp_material` of a picture, `paste` with pictures, `generation_request` with `purpose: draft` are refused) and draws the rough as lines on the name layer instead (`trace_prims`, `add_shape`, `add_stroke`). A person may place pictures there any time. `import_name` is for a hand-drawn name a person gave the agent (a scan or a photo): the agent uses it only for that, never for its own generated pictures; that scan still comes in as the draft (on the draft layer, never the name layer). Only a person (or `import_name`) marks an asset `kind: atari` with `register_assets`. Candidates never print.
- With `strict_gates` (studio projects) an approved name freezes the layout for agents; `advance to=finish` needs `art_ok`.
- `split_frame` gives the brief to the panel read first; `merge_frame` keeps the first panel's brief. Placed art needs `force: true` and moves to `studio.orphans`. `duplicate_page` keeps art on the new panel ids.
- A person's pins, prompt/size overrides (`gen.prompt_override` replaces the prompt draft), regions and `skip` cannot be changed by an agent. Approvals are person-only; an approved sheet locks the character and its face is cut out as a `face` reference.
- Limits (`studio.policy.limits`): 8 images and 2 fix rounds per panel, then the panel waits for a person.
- The final export is a person's: `genko studio export PROJECT --format pdf|tiff|png --out DIR`. It refuses with reasons: pages not finished or not approved, panels without art, unplaced lines, missing assets, effective resolution under 350 dpi (`--force`), test images (`--allow-fixture`). Missing provenance only warns.

Pilot page, style and multi-character panels (M5):

- Art starts on the pilot page (`studio.policy.pilot_page`, default the first page; `policy.pilot: false` turns it off). Other pages' panel work shows as blocked (`pilot:1`) until its art is approved.
- Approving the pilot art fixes the style (`studio.style.locked`): the image tool used most for it and a reference image (its largest panel). Later requests default to that tool and carry `refs/style_pilot.png`. Revoking the pilot art unfixes it.
- A request for a panel with two or more characters lists `steps`: generate the whole composition, report regions, then fix people one at a time with `mode: inpaint`, `parent` and `focus_character` (mask from that person's regions, only their references). `regions: ["face:hina"]` redraws only a face.

People and records (M5):

- `review_page` (agent) writes `studio/review.html` with previews, candidates, open requests and the commands a person runs; the agent sends its path to the person. `genko studio close-ticket PROJ ID --reply "…"` answers an `ask_human` question (the reply reaches the agent as a fix ticket).
- Every MCP tool call is logged to `studio/logs/tools.jsonl` (tool, ok, error codes, time; no documents or images). `genko studio stats PROJ` summarises a run.
- Every approval change is appended to `studio/audit.jsonl` with its actor (never trimmed). `genko studio audit PROJ` fails if anyone but a person changed one. `undo`/`redo` that would change an approval are refused for agents.
- D5: `genko studio eval-sample PROJ --out d5` and `genko studio eval-score d5 answers.csv`. See `docs/STUDIO_EVAL.md`.

Printing in black and white (M6):

- Monochrome pages (`spec.expression` "mono") finish placed art at render time, without touching the asset: levels, a line mask (dark and locally contrasted pixels print solid), solid black and paper white, and the mid greys in flat tone steps (default 10 / 20 / 30%). `print` draws the steps as AM dots (60 lpi, 45°) with the exact black share at any dpi (±1%), so the page is pure black and white; `proof` and `name` show the flat greys instead of dots. Settings: `studio.style.finish` for the book, `set_finish {page, frame_id, finish}` per panel: `{black, white, line_threshold, line_contrast, steps, lpi, angle, screen: am|fm}`. Colour pages are left as they are.
- Tone layers (`add_tone`, `stamp_material`) use the same dots; noise materials use FM (error diffusion).
- `derive {page, frame_id, kind: "lineart"}` extracts the lines of the adopted art (or `candidate_id`) as a black-on-transparent candidate (origin `genko`, mode `derive`, not counted in the image budget). `adopt … to: "ink"` puts it over the toned art for crisp lines.
- Balloons (fukidashi@1, SPEC BALLOON-01): every balloon is drawn by one clean renderer — true ellipses, a line of the same width at any angle, tails that run out of the outline and bend to their tip. There is no hand-drawn look. Ovals are sized to go around the text block (the name lettering measures them the same way); `add_line` without a `balloon` is `speech`, and its box without a size is 40×20 mm. Only where Genko sizes a line itself and no kind is given (`propose_lines` with `x_mm`/`y_mm` and no `w_mm`/`h_mm`; a name-plan line without a `balloon`) is one column of five characters or more set in a `capsule`. A balloon is drawn to its box: a capsule's long side is the box's long side, whatever the writing direction, and `edit_line` does not change the box — after changing a line to `capsule` or `polygon`, give it a fitting box with `move_line` `w_mm`/`h_mm`. `move_line` without `tails` leaves ordinary tails where they point (a tip the balloon would cover is put outside) and moves an `inward` tail with the box. Tails leave the outline where the line from the balloon's middle to the speaker crosses it, with a base of about a fifth of the short side. `shout` is spiky, `whisper` dashed, `thought` trails small bubbles, `narration` is a box, `capsule` has round ends, `polygon` is a many-sided outline (a machine's voice), `sfx` is large outlined lettering without a balloon. Ruby sits beside every base it belongs to. Focus and speed lines are clipped to their panel and focus lines leave the centre clear.
- Export: print, pack and PSD default to the page spec's dpi (B4 comic: 600); strip and EPUB to 150. File names are made safe for Windows. EPUB is EPUB 3, fixed layout, right to left for right-bound books. PSD: `genko export PROJ OUTDIR --format psd` writes one layered PSD per page (paper, each placed image as greyscale art, raster layers, ink, tone, effects, panel borders, one layer per balloon, page number; Unicode layer names, cropped layers, resolution set). The manual check for CLIP STUDIO PAINT and Photoshop is `docs/PSD_CHECKLIST.md`.

Hand-drawn names (M8):

- `genko studio import-name PROJ scan1.png scan2.png … [--start-page N] [--align auto|page|live]` (or the MCP tool `import_name` with files under `--root`). Each scan becomes an asset (origin `self`), is placed on DRAFT (never printed) and aligned: `page` = the scan is the whole sheet, `live` = the drawing fills the live area, `auto` = `live` when the drawing has the live area's shape, else `page`.
- Genko finds the panels (XY-cut on the scan: gutters between panel borders, specks and dialogue scribbles ignored) and proposes a layout with a confidence per panel; everything the analysis produced is in `studio/analysis/<page id>/`. `analyze_name {page, params}` runs it again.
- The agent reads the handwritten lines and proposes them: `propose_lines {page, lines: [{text ("\n" between columns), balloon?, speaker?, box01 in the scan | x_mm, y_mm[, w_mm, h_mm]}]}`. If a page has no lines, `record_review {page, kind: "atari_lines"}` says so.
- Nothing changes on the page until a person accepts: `genko studio accept PROJ PROPOSAL` (a layout over existing panels needs `--force`), `genko studio reject PROJ PROPOSAL --note "…"`, or the approval box in the app. Proposals show as an overlay in `render kind=atari`, review.html and the app.
- `next` on such pages: `read_atari`, then (after the layout is accepted) `brief_panels` (write `set_panel` briefs from the scan), then the name approval. No script is needed for pages drawn by hand.
- D8: `genko studio eval-atari truth.json` measures how many panels are recovered within 5 mm (`{"align", "pages": [{"scan", "panels": [[x, y, w, h], …]}]}`).

Colour, screens, mannequins and other agents (M9):

- Screen outputs: `--format webtoon` (all pages at `--width` px, default 800, stacked and cut into slices of at most `--max-height` px, default 1280: `001.png`, `002.png` …) and `--format sns` (one image per page, long edge `--long-edge` px, default 2048, JPEG; `--spreads` adds one image per spread). Both cut the bleed, skip the dot screen (tones are flat grey) and embed sRGB. `genko export` takes all options; `genko studio export --format webtoon|sns` (human, after preflight; no dpi check) uses the defaults.
- Colour pages (`spec.expression` "color") are never screened, also in print. Their generation requests have `color: true`, the colour style in the prompt draft, and no "colour" in `avoid`.
- Mannequins: `add_mannequin {page, pos (pelvis mm), height_mm?, rot?: [tip, turn, lean], preset?, id?}` and `pose_mannequin {page, id, preset?, joints?, rot?, pos?, height_mm?}`. Joints: neck, head, shoulders (`l_arm`/`r_arm`), elbows, wrists, hips (`l_leg`/`r_leg`), knees, ankles; each `{yaw, pitch}` in radians. Presets: stand, walk, run, sit, point, look_back, arms_up. The figure is eight heads tall and is drawn on name and proof only. A mannequin inside a panel is drawn into that panel's `guides/pose.png` and noted in `notes_for_agent`.
- Other MCP clients (Claude Code, Claude Desktop, the MCP SDK for Python): `docs/OTHER_AGENTS.md`, `integrations/claude-code/`, `integrations/generic/mcp_client_example.py`. Genko has no content filter; what is drawn depends on the agent and its image tool.

Drawing (M10, see `docs/TOOLS_PLAN.md`):

- Pen lines are vectors: `add_stroke` keeps the points (with pressure) and every render draws them at its own resolution with the line's width, colour (`rgb`) and `opacity`. Nothing is baked into pixels; a filter (`filter_raster`) turns a layer's lines into pixels first.
- `add_stroke {layer_id}` draws on any pen or paint layer; `erase {page, layer_id, points, width_mm}` cuts pen lines where the eraser passes (vector erase) and clears paint. A `locked` layer refuses both.
- Layers are composited in their order (lines included). `add_layer {kind: pen|paint|folder, name, after, id}`, `set_layer {name, opacity, blend, clip, lock_alpha, locked, visible}`, `reorder_layers`, `delete_layer`. In studio books, drawing on a printed layer still needs the name approval.
- `edit_line {wrap: vertical|horizontal, balloon}`; vertical text without breaks wraps inside its balloon (the box is the balloon's outside) in even columns.
- Panel borders print at their `border_mm` (default 0.8 mm).

Lettering (M11):

- Faces ship with Genko (SIL OFL, `native/resources/fonts/licenses/`): `antique` (the default for dialogue in a book with no usual face of its own: kana in Zen Old Mincho, kanji in Zen Kaku Gothic New), `gothic`, `mincho`, `maru`, `hand`, `sfx` (Dela Gothic One, the default for sound effects), `sfx_pop`. A font file path works too. Characters a face lacks fall back to a look-alike or the Gothic.
- Forty more faces come with Genko as files beside the program (fonts@1: a book that names one says that feature, and an older build opens it read-only). Their keys, with `label`, `category`, `use`, `kanji` (`full`, `partial`, `none`), `fallback` and `available`, are the rows after the first seven of `inspect target=fonts` → `bundled`; `categories` names the eleven categories. By use:
  - plain dialogue: `antique` (the default), `antique_genei`, `antigothic_bold`; small voices and notes: `gothic_regular`, `antigothic_medium`, `maru_regular`
  - shouts: `gothic_black`, `gothic_kiwami`, `mincho_black` (heavy), `maru_black` (lively); inner voice and narration: `mincho`, `mincho_shippori`, `mincho_hina`, `klee`
  - horror: `horror_tegomin`, `horror_chokoku` (kana only); machines and games: `dot16`, `stick`, `dot12`, `dot8`
  - cute and comic: `pop_mochiy`, `pop_rocknroll`, `cute_hachimaru`; handwriting: `hand`, `hand_kurenaido`, `marker_yusei`; period pieces: `brush_syuku`, `brush_boku`
  - sound effects: `sfx`, `sfx_pop`, `sfx_outline`, `sfx_inline`, `brush_potta`; margins: `narrow_lubrifont`
  A face with `kanji` `none` or `partial` draws the kanji it lacks in its `fallback` face, inside the same key. A face with `available: false` has no file on this computer: a line that names it is drawn in the default face, and `check` says `font_not_installed`. For a heavier voice choose a heavier face (`gothic_black`, `gothic_kiwami`, `mincho_black`) rather than `weight: "heavy"`.
- A book made new (`genko new`, `/v1/new`, `create_project`, `genko studio init`, the app's 新規…) starts with `font_path: "antique_genei"` (源暎アンチック) as its usual face: a line that names no `font` is drawn in it. A book made before keeps what it has (no `font_path`: `antique`). On a computer without that face's file the lines are drawn in `antique` and `check` says `font_not_installed` on the first page. `set_meta {font_path: ""}` goes back to `antique`.
- `edit_line {style}` (and `add_line {style}`): `font`, `size_mm` (null = fit the balloon), `tracking`, `leading` (in em; columns are 0.15 em apart by default), `align` (top / center / bottom; left / center / right for horizontal text), `outline_mm` (white halo), `rgb`, `tcy` (縦中横 for 2-3 digits or letters and !? runs, on by default; full-width digits too), `border_mm`, `fill` (white / none), `group` (balloons with the same group are drawn as one, with one outline). A key set to null goes back to the default.
- Balloon shapes (`balloon`): speech, capsule, rounded, box, polygon, cloud, thought, shout, electric, flash, whisper, narration, dotted_box, tone_box, fancy_box, heart, star, flower, diamond, sfx, none. The box is the balloon's outside; the text is centred in the space inside it and shrinks to fit unless it has a size. Shape keys of `style`: `corner_mm` 0–50 (rounded, the square kinds, polygon; 0 = square corners), `squircle` (rounded: flat sides, round corners), `sides` 5–12 (polygon, default 8), `wave_mm` 0–3 (a trembling outline), `spike_alt` 0–0.8 (shout: every other spike shorter), `dash_mm` 0.2–10 (a dashed outline), `double`, `border_mm` (0 = no outline). White on black: `fill_rgb` and `line_rgb` black, `rgb` white. Which shape for which voice: the table 「フキダシの形を選ぶ」 in the skill (`native/resources/studio/guide/SKILL.md`).
- Balloon additions (fukidashi@2, SPEC BALLOON-02): the symbol kinds `heart`, `star` (`points` 4–12, default 5, with `spike_depth`, default 0.38; `points: 4, spike_depth: 0.6` is the four-point sparkle), `flower` (`points` petals, default 6) and `diamond`; the pen's line — `pen_swell` 0–0.9 (one side heavier, the other lighter), `pen_angle` 0–360 (the heavy side; default 45, down and right), `pen_taper` 0–1 (each stroke thins toward its ends), `pen_strokes` 1–8 (strokes a smooth outline is drawn in); drips — `drip_mm` 0–30 (the box's foot becomes the drips: make the box that much taller), `drips` 1–24, `drip_width_mm` 0.3–10, `drip_seed` 0–999999 (the arrangement; the same seed draws the same drips); a tone inside any outline — `fill_tone {density 0–0.9, lpi? 20–85, angle? 0–90, pattern? dot|line, to? 0–0.9, dir?, radial?, inset_mm? 0–5}` (`to` makes a gradient tone; on a monochrome page keep it within what prints — 0.04–0.9 at 60 lpi, 0.07–0.85 at 85; the check warns `balloon_tone_light` / `balloon_tone_dark`); and `fill_gradient {to: [r,g,b], dir?, radial?}`, a smooth colour blend for colour pages (on a monochrome page use `fill_tone`'s `to`). Keys that do not apply to the kind are kept and ignored. Symbol kinds are not part of name plans: add them with `edit_line` after lettering.
- Tails: `tails: [{to: [x, y], via?: [x, y], vias?, width_mm?, kind?, fillet_mm?}]` — several per balloon, curved through `via`. `kind`: wedge (default), straight, zigzag, fade, bubbles, inward (a notch cut into the balloon, `to` inside it: a speaker outside the panel). `fillet_mm` 0–20 rounds the join with the balloon (0 = a corner). `tail` (one straight tail) still works.
- Vertical text: kinsoku at both ends of a column (closing marks hang at the end of the previous column), balanced columns, ruby runs. `reorder_lines {page, order}` sets the reading order.

Panels (M12):

- A panel is a rectangle or a polygon (`poly`, page mm; `rect` is then its box). `split_frame {tilt_mm}` slants a split; `cut_frame {p0, p1, gutter_mm, frame_id?}` cuts a panel along any line (the panel under the line's middle when no frame_id). Split nodes keep their cut (`split`: the line in the node's own 0..1 box and the gutter), so cuts follow their panel when the page is re-laid.
- `move_gutter {frame_id: the split, index?, delta_mm, gutter_mm?}` moves the gutter (and can set its width); the panels on both sides and everything inside them are laid out again. Stacks from `set_layout` move the same way.
- `set_frame {poly}` makes a free-form panel (it keeps its form when the page is re-laid; `poly: null` goes back to the cut), `border_mm` (0: no border), `bleed`.
- Reading order follows the middle of each panel (slanted boxes overlap). Ink, fills and placed art are clipped to the polygon; `set_layer {panel_clip: false}` lets a layer run out of the panels.
- Layout changes (`cut_frame`, `move_gutter`, `set_frame poly`) are refused for agents once the name is approved, like `split_frame`.

Pens, fills and selections (M13):

- `add_stroke {kind}`: `gpen` (G pen), `maru`, `kabura`, `mili` (even width), `pencil`, `fude` (brush), `marker` (see-through), `airbrush`, `fill_pen`, `white` (correction white). Also `width_mm`, `rgb`, `opacity`, `stabilize` (0 = off), `taper`, `pressure_gamma` (<1 soft, >1 hard). The look is drawn at render time, at the output's resolution.
- `fill {page, layer_id, x_mm, y_mm, rgb?, opacity?, gap_mm? (0.3), reference: page|layer}` fills the region under the point, closing line gaps up to `gap_mm`, inside the clicked panel. `fill_area {area}` fills an area. Fills are kept as patches on the layer (300 dpi masks, saved as assets).
- Areas: `{poly: [[x, y], …]}` (mm) or `{mask: {box: [x, y, w, h], png: base64}}`. `transform_area {area, matrix: [a, b, c, d, e, f]}` (x' = a·x + c·y + e, y' = b·x + d·y + f) moves, scales, turns or flips what lies in the area on that layer: lines (most of their points inside), fills and paint pixels. `delete_area {area}`. `paste {items: {strokes, patches}, matrix?}` puts copied items on a layer.
- Line fixes: `set_stroke_width {area | ids, width_mm | scale, kind?, rgb?}`, `reshape_stroke {stroke_id, points}`, `erase {mode: "to_crossing"}` (cut a line only up to where it crosses the others).
- The same rules as drawing apply: printed layers need the name approval (`strict_gates`), locked layers refuse edits.

Rulers and 3D (M14):

- `add_ruler {page, kind, points, …, frame_id?}` puts a ruler on the page: `line` [a, b], `curve` (points of a smooth curve), `parallel {angle}`, `concentric` [centre] `{ratio, angle}`, `radial` [centre] (focus lines), `perspective` (1 to 3 vanishing points), `symmetry` [a, b] `{copies, mirror}`. `edit_ruler {id, active, visible, …}`, `delete_ruler {id?}` (none: all).
- `add_stroke {snap_ruler: true}` (or `ruler_id`) makes the line follow the ruler that suits it (line and curve rulers only take lines that start within 10 mm of them); active symmetry rulers draw the line again. Rulers are guides: never printed.
- `add_mannequin`, `pose_mannequin {drag: {handle, to: [x, y]}}` points a part (chest, head, elbows, hands, fingers, knees, ankles, toes; `pelvis` moves the figure) at a place on the page. `add_prim3d {kind: box, pos, size: [w, h, d], rot: [tip, turn, lean], focal_mm}`, `edit_prim`, `delete_prim`. Figures and boxes show in name and proof renders, never in print. `trace_prims {layer_id, ids?, kind}` draws them as pencil lines on a layer: on the name layer (its id from `inspect target=snapshot`, role `name`) this is how an agent draws the name's rough, before the name is approved too.

Tones, effect lines and materials (M15):

- `add_tone {page, area | frame_id | at: {x_mm, y_mm, gap_mm?}, pattern: dot|line|cross|noise|flat, lpi, density (0..1 black), angle, gradient: {shape: linear|radial, angle, start, end}, name, id}` makes a tone layer; with none of area / frame_id / at it covers every panel. `set_tone {id, …}` changes it. On a tone layer `add_stroke` paints more tone, `erase` scrapes it (`soft: true` fades), `fill` / `fill_area` add areas. Tones sit in the layer order (a layer above covers them) and print as pure black-and-white patterns; proofs show their grey.
- `add_effect {page, kind: focus|speed|uni_flash|beta_flash|white, frame_id, params}`: focus `{center, inner: [rx, ry], count, jitter, width_mm}`, speed `{angle, count, length, curve, jitter, width_mm}`, uni_flash `{center, inner, count, length_mm, width_mm}`, beta_flash `{center, inner, spikes, depth}`; `rgb` for white lines. `edit_effect {id, params (merged, null removes), visible}`, `delete_effect`, `effect_to_layer {id, layer_id}` turns it into pen lines (効果線ペン, kind `fx`) and fills to finish by hand.
- Materials: built-in tones, gradients and effects, plus the person's own library in the config dir (pictures, drawn parts, folders). `stamp_material {page, material_id, frame_id | area | at (tones), x_mm, y_mm (effect centre, or where a picture / part goes), layer_id (pictures and parts), width_mm}` copies it into the book.

Pages and the book (M16):

- `add_page {count, after}` inserts pages; `duplicate_page {page, next_to: true}` puts the copy right after; `reorder {order}` moves pages (lines, spreads and onion skins follow).
- `set_nombre {position: bottom_center|bottom_outside|top_outside|side_outside, font, size_mm, start, hidden, hidden_size_mm, show}` sets the book's page numbers (outside = the fore-edge, which changes side each page; the hidden nombre sits in the gutter). `set_nombre {page, numero: false}` hides one page's. They print in exports and show in proofs.
- `add_line {id}` can choose the new line's id.
- `genko.checks.book(episode, project?)` lists what to fix before printing, each with a page and a place: text outside the trim or the basic frame, text too small for its balloon, overlapping balloons, low-resolution pictures, paint layers, art beyond the paper, spreads that do not face, empty pages — plus the studio preflight for studio books.

Books without agents (F2): the name → art → finish order (ink needs `name_ok`) applies only to books with `strict_gates` or a studio; a person's own book can be inked at any time.

Paper (F1):

- A page has its paper (the canvas, `width_mm` × `height_mm`, coordinates from its top left), the finished size centred on it (`trim_w_mm` × `trim_h_mm`, 仕上がり), the bleed around that (`bleed_mm`, 裁ち落とし) and the basic frame (基本枠) inside the trim (`margins_mm`: top, bottom, binding side (のど), fore-edge (小口); binding and fore-edge swap with the page's side). New panels fill the basic frame.
- Presets (`create_project spec_preset`, CLI `genko new --paper`): `commercial-b4` / `b4` (B4 sheet, finished 220×310, bleed 5, frame 180×270), `doujin-b5` / `b5` (finished 182×257, bleed 3, frame 150×220), `doujin-a5` / `a5` (finished 148×210, bleed 3, frame 120×180), `a4-mono` / `a4` (practice: the sheet is the page), `webtoon`. Old books keep their old spec (the sheet less the bleed is the trim).
- `set_page_spec {preset | paper: [w, h], trim: [w, h], bleed_mm, margins: [top, bottom, inner, outer], dpi, move: true}` puts the book on other paper and moves panels, lines, art, rulers, figures and effects onto the new basic frame.
- Bleed panels run out to the bleed; art beyond it is not printed. Spreads join where the finished sizes meet (the gutter). Print exports take `area`: `paper` (with crop marks), `bleed` (the usual for printers) or `trim`; screen exports are cut to the trim.

Image tools (`tools.json` in the config dir, never in a project):

```bash
genko studio tools example                       # an example entry
genko studio tools set openai:gpt-image-1        # or --file spec.json with {label, sizes_px, supports, notes}
genko studio tools list
```

Every agent tool is also on the shell: `genko studio call PROJECT generation_request args.json`.

HTTP: `GET /v1/pages/{n}/frames/{frame_id}.png` renders one panel; `POST /v1/assets?path=PROJECT` (image body) returns `{asset, px}`; `GET /v1/requests/{id}/files/{name}?path=PROJECT` serves a request's guides and references.

## Parity with the app (G6)

Everything a person can do in the app can be done through `apply_ops`; the ops an agent may use are listed in
`AGENT_OPS` (native/src/service/studio_service.cpp). Only the human steps stay out of reach: approvals and their undoing
(`approve`, `revoke`, `name_ok`, `advance`, `reject_sheet`, `resolve_proposal`), page locks and tickets, and
`set_bible` / `set_script` (they have their own tools).

- Pages: `add_page`, `delete_page`, `duplicate_page`, `reorder`, `set_spread`, `set_page_spec`.
- Layers: `duplicate_layer`, `merge_down` (pen onto pen stays lines; anything else becomes pixels as it showed),
  `delete_layer`, `set_layer {exportable, color, …}`, `set_layer_mask {area | fill | invert | enabled | delete}`,
  `paint_mask {points, width_mm, show}`.
- Drawing: `define_brush {key: my_…, label, base, width_mm, min_pressure, gamma, opacity, stabilize, taper, texture,
  rgb, fixed_width}` (the book keeps the definition), `gradient_fill {area?, from, to, rgb_from, rgb_to, opacity_from,
  opacity_to, shape}`, `filter_raster {kind: levels | curve | hue | blur | sharpen | mosaic, …}`, `flood_fill`,
  `erase_raster` (pictures come in through `import_image`; `put_raster` can read local files and stays out), `transform_area {warp: {perspective: [4 points]} | {mesh: [9 points]}}`.
- Lines: `emphasis_runs` (傍点), `style_runs` (`[[words, {scale, bold, rgb}]]`), `path` (a drawn balloon) and the
  style keys `rotate_deg`, `skew_deg`, `arc`, `bold`, `italic`, `outline_rgb`, `latin`, `emphasis_mark`,
  `double`, `spikes`, `spike_depth`. (`wobble` and `hand`, keys of the hand-drawn look of before, are still accepted
  and kept but no longer offered: every balloon is drawn clean; an old `wobble` is drawn as a trembling outline —
  use `wave_mm`.)
- 3D: `add_prim3d {kind: box | cylinder | stairs | floor}`.

### Windows quality round

- `derive` candidates keep their parent's placement margin (pad_mm): line art lies exactly on its picture; a
  candidate's own `mapping.pad_mm` survives import.
- `move_line` that moves or resizes a balloon pushes a swallowed tail tip back outside its outline. `check` reports
  `tail_hidden` (a tip inside its balloon) and `cut_by_panel` (a reported face or person cut by the panel edge, with
  the offset that brings it back).
- Placed art takes `set_layer_mask` / `paint_mask` (kept through saving).
- `weight` thickens less (bold em/45, heavy em/34): heavy no longer fills dense kanji at large sizes.
- EPUB and Kindle pages are cut to the finished size and the tones drawn as flat greys (`dots: true` keeps the
  print's dots); `render_page(dots=False)`.
- bible characters' `look.clothes_value` (beta | tone | white) prints the reported person's clothes the same way
  in every panel (faces and hair kept out).
- `review_candidates` in a panel with people requires `checks` {likeness 0..1, hands ok|broken|none, text
  none|some, cut none|some}; they are kept on the candidate's review.

### Quality report (the test story compared with commercial manga)

- Print export: `color` auto (default) writes a monochrome book in grey, losslessly; `bitonal` is 1-bit. PDFs are
  written by Genko (Flate, no JPEG) with MediaBox, BleedBox and TrimBox per page. preflight refuses a monochrome book
  exported as RGB (`mono_as_colour`); `genko studio export --color`.
- Balloons sit by their speaker's head (above or beside, never nearer another character, 3 mm left for the tail);
  tails and thought bubbles run to just short of the mouth. Lines carry `style.speaker_id`; finish_page moves a
  balloon nearer someone else and re-aims tails at the reported faces.
- bible@1 gains `author`, `lettering` ({speech|thought|shout|whisper|narration|sfx|title: {font, scale, weight}})
  and `props`. Defaults: shout ×1.3 bold, whisper ×0.8; no font is forced. Missing new fields are read as null.
- name_plan@1 page `tier_gap_mm` / `col_gap_mm` set the gaps (default 7 / 3). submit_name (after commit) and inspect page
  return `gutters` [{frame_id, index, width_mm, direction, from_mm, to_mm}] for move_gutter, which carries the lines along.
- name_plan@1 gains page `spread` and `title`, panel `props`, `bleed`, `slant` (mm, the border to the next panel) and
  `sfx_at` ([x, y] 0..1: sound effects go there). Templates reveal_bleed, reveal_top, finale_bleed, action_slant,
  title_top (with their bleed / slant / title slot; examples to start from, see layout_ideas). lint: fx_unknown, unknown_prop, reveal_small, emphasis_small,
  finale_small, title_missing, author_missing, unknown_font, font_not_installed (a look names one of the forty added faces
  whose file is not on this computer).
- fx words (native/src/service/fxwords.hpp): effects, manga marks by the first reported face, rain streaks (layer 効果（仕上げ）),
  or words for the art request. fx and emphasis go into the prompt. Props' references and the previous panel of the
  same place (refs/previous_panel.png) go with the art request. Sheet approval requests carry `written` (the
  bible's description) and review.html shows it beside the candidates.
- The mono finish lightens reported faces (Finish.face_light, 0.6) and smooths the art's own specks before the
  tones (Finish.smooth).

### M2 (group B of the Hermes report)

- Every MCP tool takes `session` (the conversation's own name, e.g. a Telegram thread id; 1–40 of A-Z a-z 0-9 _ . : @ -).
  Changes, the tool log and the audit record `<agent>/<session>`; `undo` takes back only that conversation's changes;
  `next claim` leases are per conversation. `genko studio call … --session` does the same from the CLI.
- A write (a writing tool, or commit=true) to a book another agent or conversation wrote in the last 15 minutes is held
  back once: `{ok: false, code: "book_in_use", others: [{actor, minutes_ago}], you}`. The same call again goes through
  (studio/presence.json keeps who wrote when, and whom each has been told about).
- `export`, `export_proof` and `upscale` over MCP wait 40 seconds; longer work goes on in the server and the reply is
  `{job, status: "running"}`. `export_status {project, job}` → `{status: running | done | failed | lost, seconds,
  result}` (studio/jobs/<job>.json). A reply that came in time also carries its `job`.
- PSD files are PackBits-compressed (layers and the merged picture): a 600 dpi B4 page is tens of MB, not ~600 MB. The
  line detection of the mono finish is several times faster at 600 dpi.
- `upscale {project, page, frame_id, candidate_id?, scale?, method?}` enlarges the adopted art (or a candidate) into a
  new candidate (`mode: "upscale"`, `upscaled: {from, from_px, scale, method}`, origin kind genko). method `genko`
  (Lanczos and firmed line edges) or an upscaler program the person registered (`genko studio upscaler add NAME
  --command "… {in} {out} {scale}"`; `inspect {target: "upscalers"}` lists them; agents cannot register one). The
  default scale reaches the book's dpi, 4× at most. Adopting it after the art approval asks for the approval again.
  preflight warns `upscaled` for enlarged art and marks it in its `dpi` table. `upscale_panel` now comes before the art
  approval request (and still after it, for art approved small).

### M3 fixes (from the Windows test report)

- `resolve_ticket {project, ticket_id, note}` (tool, and the op of the same name): the agent closes a person's fix
  instruction it has done (kind fix, assignee agent only; approval requests and ask_human questions stay the
  person's). The ticket keeps `resolved_by`, `resolved_note`; a person reopens it with `genko studio reopen-ticket`.
- `next`: a page-level instruction on a page whose name is approved is a `fix_page` item; `fix_panel` items list their
  `tickets`.
- Refusals come back in Japanese where the wording is known (the policy, strict_gates, person-only ops); the
  original English is in `detail`.
- `inspect snapshot` pages list `effects` (id, kind, frame_id, params) for `edit_effect`.
- `add_stroke` reports `{warning: "outside_panels"}` in `results` when the line lies in no panel (it would be cut
  away); `set_layer panel_clip:false` lets a layer run outside.
- `finish_page` aims focus lines and flashes at the faces reported with `report_regions` (the middle of their box,
  the clear centre around them); with no faces it says so in its notes.
- Shout balloons are sized for their spikes (letters fit inside the valleys); `balloon_overflow` measures the same way.
- Timelapse `frames` is the number of pictures in the file (the same picture twice in a row is one, shown longer);
  `recorded` is how many were recorded.
- `undo` works on books saved on Windows (the journal compares the saved bytes, whatever the line ends).

### M1 fixes (from the Hermes test report)

- `check` returns its findings in `checks` (as `preflight` does); `issues` stays the reply's own tool problems.
- `apply_ops` replies carry `results`: what some ops found or made — `replace_text` {replaced, where: [{line, page,
  count}]}, `import_psd` {layers, skipped}.
- `status` pages and `inspect snapshot` pages show `assignee` and `cover`; snapshot pages show `animation` (fps,
  frames, loop, tracks, camera, light_table). `genko studio audit` lists each approval change (`entries`).
- `import_images` takes `face_box01` [x, y, w, h] (0..1) for a character sheet's face close-up; approving the sheet
  cuts the face reference there. `request_approval` for a sheet returns each candidate's face crop as images.
- `import_psd` paths are relative to the book's folder (or absolute under --root over MCP). Its layers print in grey
  and tones on monochrome pages, as placed art does.
- Art requests: the page's turn role goes to its first (reveal) or last (hook) panel only; the English prompt carries
  the action, mood, pose and place (marked "in Japanese"); sheets and backgrounds say "artwork", not "panel".
- `balloon_overflow` says how many characters per column and how many columns the panel takes.
- EPUB / Kindle: a jacket and a back cover both appear (front first, back last); covers stand alone
  (`page-spread-center`). Per-layer PNGs apply layer masks; filters reach shape fills (they are drawn into pixels).
- Export `long_edge` defaults per format (kindle 2560, sns 2048). Tool names: `mcp__genko__<name>` (older Hermes:
  `mcp_genko_<name>`).

### K1 additions

- `add_stroke {rotation: [degrees, …]}`: the pen's barrel turn at each point (resampled to the line); brushes with
  `tip_rotation` (define_brush; the calligraphy pen) turn their flat nib with it.
- `inspect {target: "plugins"}` lists the filter plugins the person installed (<config>/plugins/*.py with NAME,
  PARAMS and run(image, **params)); run one with `filter_raster {kind: "plugin:<key>", …params}`.

### J12 additions (animation)

- `set_animation {page, fps, frames, loop, off}` makes a page a short animation (its timeline in
  `page.extra.anim`); printed, the page is its first frame.
- `add_anim_folder {page, id?, name?}`: a row of the timeline. `add_cel {page, folder, kind: pen | paint, id?, name?,
  at?}`: a cel in it (draw on it with `add_stroke {layer_id: <cel>}`); a folder's first cel shows from frame 1.
- `set_exposure {page, folder, frame, cel | null, clear?}` and `set_exposures {page, folder, cels: [[frame, cel]]}`:
  the exposure sheet (a cel shows from its frame until the next entry; null shows nothing).
- `set_camera_key {page, frame, rect: [x, y, w, h] mm | null}`: camera work, moving evenly between keys.
- `set_light_table {page, cels}`: cels always shown faint while drawing.
- `export {format: "animation", pages: [n], movie: gif | webp | png | mp4 | frames, dpi?, width?}`.

### J10 additions

- `import_psd {page, path | psd (base64), fit: paper | bleed | trim, id?, parent?, after?}`: a PSD or PSB (Photoshop,
  CLIP STUDIO PAINT, Krita…; 8/16/32-bit, RGB, grey or CMYK, raw / RLE / ZIP) as Genko layers from the bottom:
  pixels (text layers as their pictures), names, opacity, visibility, blend mode, clipping, folders and layer masks.
  Adjustment and fill layers carry no pixels and are skipped. The layers are `<id>-1`, `<id>-2`…; a raster edit
  (the name gate applies).
- `set_timelapse {on}`: while on, every save leaves a small picture of each changed page in `studio/timelapse/`.
- `export` formats: `cmyk` (CMYK TIFF), pdf `color: rgb | cmyk | gray` and `icc` (the printer's CMYK profile; without
  one, black on K alone and at most 320% ink), `layers` (a transparent PNG per layer, per page), `kindle` (fixed
  layout EPUB with the Kindle metadata, JPEG pages of one size, `long_edge` 2560), `timelapse` (`movie`: webp | gif |
  png | mp4 with ffmpeg; `fps`, `seconds`, one page in `pages`). RGB files embed the sRGB profile; the layered PSD
  now keeps opacity, blend, clipping and masks.

### J9 additions

- `add_cover {kind: front | back | jacket, spine_mm, flap_mm}`: covers are pages at the end without nombre; a
  jacket is one sheet [flap][front][spine][back][flap] (right-bound). Exports name them cover_front / cover_back /
  cover_jacket; EPUB puts the front first and the back last.
- `replace_text {find, replace, regex?, case?, pages?, speakers?, must_find?}` over every line.
- `for_pages {pages: [n] | all | body, ops}` runs the ops on each page (checked like any other op).
- `set_assignee {pages, who}` (担当).

### J8 additions

- `add_figure {pos (pelvis), height_mm, body {heads, shoulders, hips, build, legs}, preset | pose_id, mirror, keep,
  joints {name: {x, y, z}}, hands {l, r}, hold, rot}`; `pose_figure {id, pose_id, mirror, keep, joints (merged) |
  set_joints, body, hands, hold, preset, rot, pos, drag {handle, to}}`
  (joints: hip, spine, chest, neck, head, l/r_arm, l/r_elbow, l/r_wrist, l/r_leg, l/r_knee, l/r_ankle; x swings toward
  the viewer, y twists, z turns in the picture; presets stand, walk, run, sit, point, arms_up, think, kneel, peace;
  hands open, relaxed, fist, point, peace, grip).
- `add_head {pos, size_mm, rot}` (the face's centre and eye lines), `add_hand {pos, size_mm, side, pose, rot}`,
  `import_model {obj (OBJ text) | glb (a .glb / .vrm, base64) | gltf (text), size_mm, pos, rot, name}`.
- `set_camera {turn, tip, roll, focal_mm, target | off}` turns every 3D on the page together; `set_light {dir,
  ambient}`.
- `render_prims {layer_id, ids?, lines, surfaces, tone {lpi}, light?, width_mm, kind}`: pen lines with hidden parts
  left out, and the lit surfaces as greys (with `tone`, the layer prints them as dots). `trace_prims` also leaves
  hidden lines out for figures, heads, hands and models.
- The pose library (SPEC FIGURE-02, figures@1, figures@2): over six hundred original poses in categories (stand, fashion, walk,
  run, sit_chair, sit_floor, kneel_squat, everyday, pinup, relax_bed, lie, upper_body, turn, point, emotion, talk,
  hands_props, sports_action, action, dance, heroic, work_life, and the pairs couple and two_people), each `"<category>/<name>"` with Japanese and English names and tags. `add_figure`/`pose_figure {pose_id}` puts its joints and hands in place as a preset does and keeps
  `pose_id` (and `hold`, what its hands hold); `mirror: true` swaps left and right (`"<id>~m"`; without `pose_id`, the
  figure's own pose); `keep: "ground"` keeps the figure's lowest point where it was (sitting down keeps the floor;
  default `"pelvis"` keeps `pos`); `hold {l, r: cup|phone|paper|bag|umbrella|book|pen|sword|bat|ball | null}` is drawn
  in the hand (shaded, traced, in guides/figures.png in the holder's colour; `props: false` hides it). A prop that can
  be held another way takes `"<prop>:<way>"` in place of the prop's name: `sword`, `bat`, `umbrella` — `forward`
  (tilted in the fist so that it carries on the forearm's line when the wrist bends 0.52 to the little finger's side: a
  thrust, a point) or `down` (the reverse grip); `bag` — `shoulder` (on a strap over that hand's shoulder, the bag at
  the hip, the strap through the fist: put the fist before the chest, below the shoulder) or `elbow` (hanging from the
  crook of that arm). The prop alone is held as it always was; a way that is not the prop's is refused ("a bag's way
  is shoulder or elbow (bag:shoulder), not …", "a cup has no way (…)"); mirror keeps the way. A pair pose
  (couple/…, two_people/…: `pair: true` in figure_poses) places two figures: `add_figure {pose_id, partner_id?,
  partner_body?}` adds the partner b beside a; `pose_figure {id, pose_id, partner_id?}` poses the figure as a and its
  partner (the figure named — a new id adds one — or the one with the same `pair` key) as b, b placed and turned from a.
  Both keep `pose_id` `"<id>#a"`/`"#b"` and one `pair` key; a figure's own pose (drag, preset, another pose_id, mirror
  alone) ends the pair for both. `"<id>#a"` alone is one person of a pair on one figure. A hand is also `{pose, curls, spread (fingers fanned 0..1), thumb (across the palm
  0..1)}` (and `add_hand`/`pose_figure` of a hand take `spread`, `thumb`). A drag forgets `pose_id`. Unknown ids are
  refused ("no pose <id> (figure_poses lists them)"). A book whose prims say any of these keys names `figures@1`
  (and `figures@2` while a figure's `hold` says a way).
  The ids are in `native/src/core/data/figure_poses.json`; list them with the tool `figure_poses` (reads only, `project`
  may be left out): `category`, `tags`, `query` (Japanese or English words, each to match), `contact`, `support`,
  `props` (true: hands that hold something), `limit` (50) and `offset`; `random: n` picks n of those that match from
  `seed` (`"fp-<16 hex>"`; left out, a new one comes back to ask the same pick again); `sheet: true` adds a picture of
  them (24 at most; `views` front / three_quarter / side, `body` as add_figure's). It answers `categories` with counts,
  `poses` (id, ja, en, category, tags, hands, contact, support, props, symmetric) and `total`. Put one on a figure with
  `apply_ops` → `pose_figure {page, id, pose_id, mirror, keep: "ground"}`. From the shell: `genko studio figure-poses
  [--category …] [--tags a,b] [--query …] [--random n --seed …] [--sheet DIR] [--check]`. In the app: 定規・3D →
  ポーズ集… (or ツール → 3D → ポーズ集…).
- Figures, heads and hands are one smooth, seamless body (SPEC FIGURE-01): an artist's mannequin of a realistic adult
  build (ribcage, waist and pelvis, pectorals or breasts, collarbones, shoulder blades, limbs that taper, feet with a
  heel, an instep and toes), a calm face in shallow relief without drawn features (brow, eye sockets and lids, nose,
  closed lips, small flat ears), hands with three-jointed fingers and a thumb (palms toward the body), shaded
  smoothly. Their traced lines are outlines only (the silhouette, the outlines seen inside it, the fingers; a head's
  outline stays a clean oval, its face's own profile from the side), plus the head's pencil guides; no mesh edges.
  Boxes, scenes and imported models trace as before. Lines already traced stay as they were.

### Figures as generation guides (SPEC FIGURE-01..03)

- `generation_request` for a panel (mode new; fixes and upscales keep their parent's size and get none) draws the panel's figures, heads and hands (those with
  the panel's `frame_id`, or with no `frame_id` and their middle in the panel) into `guides/figures.png`: black ground,
  each person a material colour from a fixed palette in the panel's order (warm beige, lavender, olive, teal, salmon,
  green, orchid, amber, cornflower, terracotta, mint, rose), lit by the page's light (`set_light`) with a fill, a soft
  sheen and a small highlight (the forms read in the light and in the shade), seen by the page's camera
  (`set_camera`); no lines, no face marks. `guides/regions.png` paints each person's silhouette as one clean shape
  (slits narrower than about 2 % of the long side closed — an arm beside the body —, then grown about 1 %) in the same
  colour, black where nobody is. Without 3D figures,
  a panel with two or more people in the brief gets `guides/regions.png` from the brief's places; a panel with one
  person or none gets neither (its request is as before, byte for byte).
- Size: the request's `size.suggested_px` (≈ 1 MP, multiples of 64), or, when `tool` names a tool of `tools.json`, the
  first of `size.tool_sizes` (the tool's size nearest the panel's shape; the panel in the middle, the rest of the
  picture beyond it). The output image must be exactly `request.control.px`.
- With the user's PS5 AI Anima: upload `guides/figures.png` (`POST /api/inputs`) and generate with `controlnet:
  lllite_3dpose`, `control_image_id`, `control_strength: 1`, CFG 1 and exactly that width and height; for two or more
  people `guides/regions.png` goes to the regional control (`lllite_regional`), ended early. Other tools: any 3D-mesh
  pose control; a tool that only takes reference images gets `files.image_order` from the front.
- Look before asking: `render {page, frame_id, kind: "guide:figures"}` (or `"guide:regions"`).
- A tool profile for the PS5 (1024 px a side at most, 64 px steps), `genko studio tools set ps5:anima --file ps5.json`:

```json
{"label": "PS5 AI Anima",
 "sizes_px": [[1024, 1024], [896, 1024], [1024, 896], [832, 1024], [1024, 832], [768, 1024], [1024, 768],
              [704, 1024], [1024, 704], [640, 1024], [1024, 640], [576, 1024], [1024, 576], [512, 1024], [1024, 512]],
 "notes": "guides/figures.png → lllite_3dpose, regions.png → lllite_regional; the output exactly request.control.px; CFG 1"}
```

  (Add `supports` as the tool really has them: without it a tool is taken to accept references, edits and masks.)

### J7 additions

- `inspect materials` lists every kind: tone, effect, image, lines (marks 漫符, props 小物, traced backgrounds),
  lettering (描き文字, with its `text`), brush, prim (3D figures, boxes, scenes); each with `folder` and `tags`.
- `stamp_material`: lines on `layer_id` at `x_mm/y_mm`; lettering becomes a line there; a brush is added to the
  book (`define_brush`, key `my_…`, then usable as `add_stroke {kind}`); a prim is a 3D guide at `x_mm/y_mm`.
- Packs (a folder or .zip with pack.json and pictures, or just pictures) are the person's library: imported and
  exported in the app (materials panel → 素材パック).

### J6 additions

- Panels: `set_frame {curves: [mm per edge] | null, bow: {edge, mm}, line: {kind: solid | double | dashed | dotted |
  rough, rgb?, gap_mm?, dash_mm?, wobble_mm?} | null}` (edges run from corner i: top, right, bottom, left for a
  rectangle; + bows out).
- Lettering style keys: `scale_x` (長体 < 1 < 平体), `gradient {rgb_from, rgb_to, angle}`, `fill_png` (letters
  painted with a picture), `warp` (the letters' four corners as shares of their box), `text_path` ([[x, y]…] mm
  from the box's top left), `features` (OpenType forms: jp78, jp90, trad, expt, hwid…; across text), `yakumono`
  (default true: paired punctuation set half wide), and variation selectors in the text (異体字).
- Balloons: `balloon: picture` with `style.picture` (base64 PNG), or `stamp_material {material_id, line_id}` with an
  image material; `spike_jitter`, `bumps` (cloud); tails take `kind: wedge | zigzag | fade | bubbles`.
- Effects: speed lines `path` + `spread_mm` (along a curve); focus lines `inner_path` (any clear shape), `twist`.
- Tones: patterns `check | brick | wave | grid | hatch | star | sand | image` (`scale_mm`, `tile_png`);
  `set_layer {screen: {pattern, lpi, angle, black, white} | null}` (a layer's greys print as a halftone); the
  checks report `tone_moire` for overlapping tones at different angles or line counts.
- Rulers: kinds `parallel_curve`, `multi_curve` (`points2`), `radial_curve` (`center`); any ruler may have
  `layer_id` (only for that layer); perspective `lock_horizon`, `horizon_y`, `fixed`; `ruler_to_layer {id,
  layer_id, width_mm}` draws a ruler's own line (定規ペン).
- Materials: kind `lettering` (描き文字: text, balloon, style, size); `stamp_material` puts it as a line.

### J5 additions

- Layer kinds in `add_layer`: `fill {rgb}` (ベタ塗り), `gradient {gradient: {from, to, rgb_from, rgb_to, opacity_from,
  opacity_to, shape}}` and `adjust {adjust: {kind: levels | curve | hue | invert | posterize | threshold |
  gradient_map | bitonal, …}}` (a correction layer: it changes what is under it at render time and can be changed
  again with `set_layer {fill | adjust}`; its opacity, mask and clip apply).
- `set_layer {effect: {border: {width_mm, rgb}, water_edge: {width_mm, strength}} | null, color_prints}` and the blend
  modes `darken`, `lighten`, `color_burn`, `color_dodge`, `linear_burn`, `soft_light`, `hard_light`, `difference`,
  `exclusion`, `subtract`, `divide`, `hue`, `saturation`, `color`, `luminosity` (besides normal, multiply, screen,
  add, overlay).
- Several layers: `merge_layers {ids}` (into the lowest, as they showed), `merge_visible {copy?}` (copy: a new
  layer on top), `group_layers {ids, name?}`, `move_layers {ids, parent?, after?}`, `set_layers {ids | all, …}`,
  `convert_layer {id, to: paint | pen}` (pen: the pixels traced into lines).
- `set_paper {page?, rgb | null}` (用紙色), `liquify {layer_id, points, width_mm, strength, mode: push | pinch |
  bloat | twirl_cw | twirl_ccw}` (pixels and pen lines), `transform_area {interp: nearest | bilinear | bicubic}`.
- `filter_raster {kind}` also takes `motion_blur`, `radial_blur`, `zoom_blur`, `noise`, `wave`, `twirl`, `lineart`,
  `invert`, `posterize`, `threshold`, `gradient_map`.

### J4 additions

- `vector_edit {page, layer_id, action: move_point | add_point | delete_point | connect | cut | recolor | delete,
  stroke_id?, ids?, index?, to?, at?, rgb?}`.
- `fill_gaps {page, layer_id, max_mm?, rgb?, area?}` (塗り残し).
- Colours are plain `rgb` in every op; the colour sets, history and the main / sub / transparent colours are
  the app's (drawing with the transparent colour is an `erase`).

### J3 additions

- Brushes: new built-ins (calligraphy, water, spray, stipple, dotline, dashline, lace, grass, leaves, hearts,
  stars); `define_brush` also takes `tip` (round | flat | image with `tip_png`), `tip_angle`, `tip_ratio`,
  `tip_follow`, `pattern`, `spacing`, `scatter`, `stamp_size`, `size_jitter`, `turn_jitter`, `count`, `speed`,
  `post_smooth`, `aa`. `add_stroke {post_smooth}` overrides the brush's.
- `smudge {page, layer_id, points, width_mm, strength, mode: blur | smudge | blend}` on paint layers.
- `erase {mode: cut | to_crossing | whole}`.
- Photoshop .abr sampled tips are read (people import them in the app, or `genko brushes import-abr`).

### J2 additions

- `add_shape {shape: line | polyline | curve | rect | ellipse | polygon, points | box, sides?, radius_mm?, closed?,
  line?, fill?, rgb?, fill_rgb?, width_mm?, kind?}`.
- Areas everywhere: besides `poly` and `mask`, `rect`, `ellipse`, `layer`, `color {x_mm, y_mm,
  tolerance?, contiguous?}`, `all`, `saved` (kept with `store_area {name, area}` / `forget_area`), and
  `union` / `intersect` / `subtract` of areas, with `invert`, `grow_mm` (negative shrinks) and `feather_mm`.
  `apply_ops` turns them into a mask before the op runs.
- Guide lines: `add_ruler {kind: guide, axis: h | v, at}`.

### H5 additions

- `inspect` targets: `materials` (id, name, kind, folder — what `stamp_material` takes), `fonts` (the bundled
  `style.font` keys — the seven faces compiled in, then the forty installed as files, each with its category, use,
  kanji, fallback and whether its file is there — and the computer's fonts by path), `brushes` (built-in `add_stroke` kinds, the book's own,
  the person's library).
- `snapshot` layers carry `title`, `kind`, `opacity`, `blend`, `clip`, `locked`, `mask`, `color`, `parent_id`,
  `reference`, `panel_clip`; lines carry `w_mm`, `h_mm`, `balloon`, `wrap`, `style`; pages list their 3D prims.
- `render {layer_id}` shows one layer alone on white; `mode: print` is the print look.
- New in H3/H4: balloon `electric`, `style.weight: normal | bold | heavy` (also in `style_runs`), `add_scene
  {kind: room | classroom | corridor | street, pos?, size?, rot?, focal_mm?}`, `set_layer {reference}` and
  `fill {reference: "reference"}`.

Tools: `check` (the same pre-press check as the app; `preflight` also returns it under `checks`), `undo` (the
agent's own latest saved change only), `export {format: pdf | tiff | png | psd | pack | epub | strip | webtoon | sns,
pages?, dpi?, area?, width?, max_height?, long_edge?, jpeg?, spreads?}` → files under `<project>/exports/`. The
official export, recorded as the export approval, stays with people.

