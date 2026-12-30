---
name: genko-manga
description: Genko Studio を MCP で操作して、企画から漫画のネーム（コマ割り・台詞の配置と、線で描くラフ）、作画（ネームの承認の後に、生成した絵をコマに置く）、仕上げ、書き出しの依頼までを進める手順。漫画のネーム、コマ割り、作画、Genko の話が出たら使う。
---

# Genko で漫画を作る

Genko は漫画原稿のシステムで、MCP サーバー `genko` として接続されている（道具は `mcp__genko__<名前>`。古い Hermes（v0.21 より前）では区切りの `__` が `_` 1 つになる）。
Genko は文章も絵も作らない。企画書・脚本・ネーム計画、ネームのラフ、作画の絵は、あなたが作る。ネームのラフは Genko の道具で線として描き、
作画の絵は画像ツールで作ってネームの承認の後に取り込む。Genko はそれを検査し、コマ割りと縦書きの写植を計算し、
絵の依頼パック（サイズ・プロンプトの下書き・ガイド画像・参照画像）を用意し、取り込んだ絵をコマに置いて仕上げる。
承認と本番の書き出しは人間が行う。この文書の最新版は resource `genko://guide/skill` で読める。

## 最初に

1. `mcp__genko__projects` でプロジェクトを確かめる。無ければ `mcp__genko__create_project`（例: name `summer.genko`、pages 8。一気通貫で仕上げて最後にまとめて人の確認を受けるなら `autonomy: "review_at_end"`）。
2. `mcp__genko__inspect` を `target: "rules"` で呼び、ネームの規則を読む。入力の形（`target: "schemas"`）は、書いたものがエラーで返ってきたときだけ読めばよい。

## 会話の名前（session）

同じ Genko を複数の会話（Telegram のスレッドなど）から使うときは、どの道具にも `session` に会話の名前（例 スレッド番号 `"9204"`）を渡す。
変更は `ai:<名前>/<session>` で記録され、`undo` はその会話の変更だけを戻し、`next` の `claim` もその会話のものになる。
別の会話がこの 15 分に書いた原稿に書き込もうとすると、一度だけ `code: "book_in_use"` で止まる（書き込まない）。
人に確かめてから同じ呼び出しをもう一度すれば通る。別々に進めるなら、原稿を複製して使う。

## ループ

1. はじめに `mcp__genko__next` で次の作業を1つ取る（他のエージェントと並行して動くときは `claim: true`）。`tools` に使う道具の目安がある。
   書く道具の返事には次の作業が `next` に入っているので、続けて `next` を呼ばなくてよい。
2. 作業の種類ごとに下の手順で進める。
3. 書く道具はそのまま `commit: true` で呼んでよい（エラーがあれば何も書かずに返る）。`issues` に `severity: "error"` があれば、`path` の場所だけを直して送り直す。
4. 同じ指摘が 3 回直しても消えないときは、無理に続けず `mcp__genko__ask_human`（`page`、あれば `frame_id`、`item` に作業の種類）で人間に相談する。その作業は人間が閉じるまで `next` に出なくなるので、次の作業へ進む。
5. `next` の `items` が空で `waiting_for` だけになったら、人間の承認待ち。下の「承認を頼む」をする。

## ネーム

- `write_bible`: 企画書を書いて `mcp__genko__set_bible`。登場人物の `tokens_en`（英語の見た目の記述）は、絵の依頼にそのまま入るので丁寧に書く。
  - `author`: 作者名（扉に入る）。
  - `lettering`: 作品に合う文字の設定。種類（speech・thought・shout・whisper・narration・sfx・title）ごとに `font`（`inspect` の fonts の key）・`scale`（大きさの倍率）・`weight`。
    ジャンルと雰囲気で選ぶ。空なら台詞と同じ書体。叫びは 1.3 倍・太字、ささやきは 0.8 倍が既定。例:
    - 少年・青年・アクション: 叫び `gothic`、心の声 `maru`、ナレーション `mincho`。
    - シリアス・ミステリー: ナレーション `mincho`、心の声は書かずに台詞と同じ書体で静かに。
    - ギャグ・コメディ: 叫び `sfx_pop` か `gothic`、ツッコミも `gothic`、心の声 `maru`、ナレーション `maru`。
    - かわいい・日常・恋愛: 台詞 `maru`、心の声 `hand`、ナレーション `maru`。
    書体はほかにもある（`inspect` の fonts の `bundled`。`category` と `use` に使い道がある）。場面で選ぶ:
    - ふつうの台詞: `antique_genei`（新しく作る本のいつもの書体）・`antique`（前からの本のいつもの書体）・`antigothic_bold`
    - 小声・注記: `gothic_regular`・`antigothic_medium`・`maru_regular`
    - 叫び: `gothic_black`・`gothic_kiwami`・`mincho_black`（重い）・`maru_black`（元気）
    - 心の声・語り: `mincho`・`mincho_shippori`・`mincho_hina`・`klee`
    - ホラー: `horror_tegomin`・`horror_chokoku`（かなだけ）
    - 機械・ゲーム: `dot16`・`stick`・`dot12`・`dot8`
    - かわいい・ギャグ: `pop_mochiy`・`pop_rocknroll`・`cute_hachimaru`
    - 手書き: `hand`・`hand_kurenaido`・`marker_yusei`
    - 時代もの: `brush_syuku`・`brush_boku`
    - 効果音: `sfx`・`sfx_pop`・`sfx_outline`・`sfx_inline`・`brush_potta`
    - 欄外: `narrow_lubrifont`
    `kanji` が `none`・`partial` の書体は、持っていない漢字を `fallback` の書体で描く。`available` が false の書体は、このパソコンに書体のファイルが無く、アンチックで描かれる。
    `create_project` で作った本のいつもの書体（`font` を決めていない台詞の書体）は `antique_genei`（源暎アンチック）。前からの本はアンチックのまま。
    `weight: "heavy"` は画数の多い漢字の中の白をつぶしやすい。声を重くしたいときは、太い書体（`gothic_black`・`gothic_kiwami`・`mincho_black`）を選び、`weight` は `bold` までにする。
  - 人物の `look.clothes_value`: 服の印刷の仕方（`beta` 黒ベタ・`tone` トーン・`white` 白）。報告した人物の範囲に、どのコマでも同じに効く（黒い服が灰色になったりベタになったりしない）。
  - `props`: 何度も出る小物（id・name・desc・tokens_en）。参照画像は `apply_ops` の `attach_reference`（`target.prop_id`）で付ける。コマの `props` に id を書くと、その参照が絵の依頼に付く。
- `write_script`: 脚本を書いて `mcp__genko__set_script`。beat ごとに `page` を決める。見せ場（reveal）は偶数ページの先頭、引き（hook）は奇数ページの最後。
- `plan_page`: `mcp__genko__inspect`（target `page`）でそのページの beat を読み、ネーム計画を書いて `mcp__genko__submit_name`。
  - コマ割りは緩急で決める（詳しくは `inspect` の `rules`「コマ割りの緩急」）:
    - beat の重さでコマの大きさを決める。いちばん重い beat に基本枠の 3〜6 割、軽い beat は小さく（まとめてもよい）。全部同じ大きさにしない。
    - めくり（偶数ページの先頭）に見せ場の大ゴマ。奇数ページの最後は引き。
    - 視線は右上から入り左下へ抜ける。大ゴマは流れの途中で目を止める所に。
    - 前のページと段の数・大ゴマの位置・コマの数を変える。
    - 斜め（`tilt_mm`・`slant`）は動きと衝撃、断ち切り（`bleed`）は広がりと迫力、重ね・差し込み（`insets`）は同じ瞬間の反応、はみ出し（`overflow`）は枠を破る勢い、枠なし（`border_mm: 0`）は回想と静けさ、広い間（`gap_mm` 10〜15）は時間の経過。会話のページに斜めは使わない。
    - 定型（`template` の `reveal_top`・`reveal_bleed`・`finale_bleed`・`action_slant` など）は例。そのまま並べず、`tiers` に書き直して崩す。
  - 案の束から選ぶ: `mcp__genko__layout_ideas`（`page`、下書きの `plan`、`preset` は talk / standard / action / showcase、見せ場のコマの番号 `focus`）で 12 案が出る。
    `summary` と `like_pages`（前後のページと似ている案）を見て選び、よい案は `base` に `skeleton` を入れて `variation` で崩した束を出す（今のページを崩すなら `base_page: true`）。
    選んだ案の `plan` をそのまま `submit_name` に送り、プレビューを見て自分で直す。計画の slot は p1, p2, … の読み順にしておく（案に無い slot のコマは外れて `plan_dropped` に出る）。`plan` を渡さなかったときは `tiers`・`insets` をそのまま入れ、`template` を null にし、`panels` の slot ごとに `skeleton.panels` の `bleed`・`border_mm`・`overflow` を足し、`slant` は null にする。
  - 境目ごとの間と斜めは段・列・行の `gap_mm`・`tilt_mm`（その後ろの境目）。ページの `spread: true` で次のページと見開き。コマの間の既定はページの `tier_gap_mm`（段の間、既定 7）と `col_gap_mm`（横に並ぶコマの間、既定 3）。できたあとで動かすときは inspect page の `gutters`（frame_id と index）を move_gutter に渡す。
  - 単調さの警告（止めない。直してから進む）: `layout_repeats`（3 ページ続けて似た段組 → このページの段の数・大ゴマの位置を変える）、`layout_flat`（コマの大きさの差が小さい → 重い beat を大きく）、`reveal_beat_small`（見せ場のコマが小さい → 大ゴマか断ち切り）、`book_without_accent`（本に斜めも断ち切りも無い → 見せ場や動きのページで使う）。
  - 1 ページ目を扉にするなら `title: true`（`template` は `title_top` か `reveal_bleed`）。題名と作者名が入る。
  - `fx` の言葉（雨・汗・集中線・水しぶきなど。知らない言葉は警告が出る）は仕上げで Genko が描くか、絵の依頼文に入る。`emphasis` も依頼文に入る。
  - 効果音（balloon `sfx`）は、コマの `sfx_at`（音の出どころ、コマの中の 0..1 の [x, y]）の近くに置かれる。
  - 台詞は話者の顔の近くに置かれ、短い尾が話者を指す（コマに話者 1 人だけ・顔のすぐ横なら尾は付かない）。
    コマの枠にかかることもある。同じ人の続く台詞は、2 つのフキダシがつながって置かれる。人物の `pos` を絵の配置どおりに書く。
  - 台詞の書き方（写植）:
    - `breaks` は意味の切れ目（文節）で折る。「まんが作りの／モヤモヤを／ズバッと解決する／このコーナー！」。1 列 5〜8 字、列の長さは揃えない。
    - 台詞の終わりの「。」は書かない（Genko も描かない）。文の途中の「。」は列を変える。「！」「？」「……」はそのまま。
    - 形は気持ちで選ぶ（ネーム計画の `balloon`）: 普通の会話 `speech`、1 列の短い台詞 `capsule`（両端の丸い形。ネーム計画では Genko が言葉に合う箱を作るので、縦 1 列なら縦長になる）、説明・解説 `rounded`、
      心の声 `thought`、叫び・驚き `shout`、ささやき `whisper`、電話やテレビ `electric`、機械の声・アナウンス `polygon`、
      場面の説明 `narration`。1 ページに 1 種類だけにしない。細かい形（長短のトゲ・ふるえる線・切れ込むしっぽ）は、
      ネームができたあと `edit_line` で足す（下の「フキダシの形を選ぶ」）。
    - 呟き `aside`: フキダシ無しの小さな手書き文字（少し傾く）。独り言・ツッコミ・「やってもた…」のような漏れた声、絵の説明書き
      （「男女入れ替えもの」）に。1 ページに 1〜3 か所。
    - 名札: コマの人物に `tag`（「スクール担当 つら姉」）。その人物のそばに小さな角丸の囲みで横書きに入る。人物紹介・解説漫画の初登場で。
    - 飾り枠: 見出し・テーマの提示・箇条書きのメモは `fancy_box`（二重線と角飾り）、`tone_box`（薄いトーンを敷いた囲み）、
      `dotted_box`（点線の囲み）。しっぽは付かない。
    - 要点だけ大きく・太く: `{太|心地よさのこと}`・`{大|…}`（台詞の中の一部）。1 つのフキダシで 1 か所まで。
    - 短い返事（「はい」「え？」）は短いまま。長い台詞は 2 つのフキダシに分ける（同じ人なら並べて置かれる）。
- ネームのラフを描く: `submit_name` でコマと台詞ができたら、コマの中の人物・物・背景をラフ（アタリ）として、そのページのネームのレイヤーに鉛筆の線で描く。
  ネームのレイヤーは印刷されず、ネームの承認の前でも描ける。
  ネームの段階では画像を作らない・置かない。使わない道具: `import_image`、`generation_request`（`purpose: draft` も）、`import_images`（draft の依頼への取り込みも）、
  `take_panel_art`、`adopt`（`to: draft`）、`place_asset`（`to: draft`・`name`）、画像の素材の `stamp_material`、画像を含む `paste`、
  `import_name`（人が描いて渡したアタリのスキャン・写真を取り込むときだけ使う。自分で作った絵には使わない）。
  ネームの承認の前に、ネーム・下描き・印刷に出さないレイヤーへ画像を置こうとすると、エージェントは断られる（`place_asset`・`adopt`・`take_panel_art`・
  `generation_request` の draft・`stamp_material`・`paste`。人が描いたアタリを `import_name` で取り込むときだけは下描きに入る）。画像はネームの承認の後、作画で使う。
  1. ネームのレイヤー: `inspect`（`target: "snapshot"`、`page`）の `layers` で `role` が `name` のレイヤーの `id`。下の op の `layer_id` にはこれを入れる。
     はじめに `set_layer`（`layer: "name"`、`panel_each: true`）にしておくと、線はそれぞれ描き始めたコマの中だけに出る（コマからはみ出す人物の線が隣のコマに入らない）。
  2. 人物: コマごとに `add_figure`（`preset`: stand・walk・run・sit・point・arms_up・think・kneel・peace、`hands`）か `add_mannequin`（`preset` に look_back もある）を、
     ネーム計画の人物の位置（プレビューの赤い枠）に合わせて置く。`pos` は腰の位置（ページの mm で `[x, y, 0]`）で、頭の上端はおよそ y から `height_mm` の半分だけ上。
     `height_mm`（全身の高さ。`add_figure` は 10〜400）はショットで決める: ロング（引き）はコマの高さの 1/3〜1/2、フル（全身）はコマに収まる高さ、
     バストはコマの高さの 2 倍ほど、アップは 3〜4 倍（頭と肩だけがコマに入り、腰はコマの下の外になる）。
     向きは `rot`（`[tip, turn, lean]`、ラジアン。turn 1.57 で横向き、3.14 で後ろ向き）、手足は `pose_figure`・`pose_mannequin`。
     ポーズ集（立つ・座る・寝る・感情・話す・物を持つ・スポーツ・アクション・ダンスなど六百あまり）から選ぶなら、`mcp__genko__figure_poses` で一覧を見て（`category`・`query` の言葉・
     `random` でランダム・`sheet: true` で一覧の絵）、その `id` を `add_figure` か `pose_figure` の `pose_id` に渡す
     （`mirror: true` で左右反転、`keep: "ground"` で足もとの高さを保つ）。手に持つ物（`hold`: 剣・バット・傘・鞄・カップ・スマホ・紙・本・ペン・ボール）は手の中に描かれる。
     二人のポーズ（分類 `couple`・`two_people`、一覧で `pair: true`）は、`add_figure` に `pose_id` を渡すと相手（`partner_id`）も一緒に置かれ、
     `pose_figure` なら `partner_id` の人形（無い id なら足す）が相手になる。
  3. 線にする: `trace_prims`（`layer_id`、`ids` に人物の id、`kind: "pencil"`）で、人形が鉛筆の線になってネームのレイヤーに入る（3D の人形・頭・手は輪郭の線だけ。隠れた線は省かれる）。
  4. 物と背景: `add_shape`（`layer_id`、`shape` は rect・ellipse・line・polyline・curve・polygon、`kind: "pencil"`）で机・窓・建物の箱や地面の線を描く。
     3D の小物（`add_prim3d` の `kind: "prop"`）や背景（`add_scene`）を置いて `trace_prims` してもよい。
  5. ほかの線: `add_stroke`（`layer_id`、`points` はページの mm、`kind: "pencil"`）で、視線や動きの向き、効果の目印などを少し足す。
  6. 見て直す: 線だけを見るときは `render` の `layer_id` にネームのレイヤーを渡す。構図を変えるときは、そのコマの線を `delete_area`
     （`layer_id`、`area: {"rect": コマの [x, y, 幅, 高さ]}`）で消し、人形を `edit_prim`（`pos`・`rot`・`size`）・`pose_figure`・`pose_mannequin` で動かして `trace_prims` し直す。
  7. 構図が決まったら、人形を `delete_prim` で消して線だけを残す（人形は印刷されないが、残すとネームの画面で線に重なって見える）。
  例（`apply_ops`。B4 の 1 ページ目に、ネームのレイヤーの id を入れて送る）:
  ```json
  {"project": "summer.genko", "commit": true, "ops": [
    {"op": "set_layer", "page": 1, "layer": "name", "panel_each": true},
    {"op": "add_figure", "page": 1, "id": "hina", "pos": [170, 250, 0], "height_mm": 110, "preset": "point", "rot": [0, 0.6, 0]},
    {"op": "add_mannequin", "page": 1, "id": "sora", "pos": [80, 255, 0], "height_mm": 100, "preset": "look_back"},
    {"op": "trace_prims", "page": 1, "layer_id": "<ネームのレイヤーの id>", "ids": ["hina", "sora"], "kind": "pencil"},
    {"op": "add_shape", "page": 1, "layer_id": "<ネームのレイヤーの id>", "shape": "rect", "box": [45, 285, 60, 25], "kind": "pencil"},
    {"op": "add_stroke", "page": 1, "layer_id": "<ネームのレイヤーの id>", "kind": "pencil", "points": [[45, 110], [212, 110]]},
    {"op": "delete_prim", "page": 1, "id": "hina"},
    {"op": "delete_prim", "page": 1, "id": "sora"}]}
  ```
- `review_name`: `submit_name` の返事に付いた画像で、読み順の迷い・窮屈なコマ・弱いめくり・大きさの差の無い割りを確かめる（見返すときだけ `mcp__genko__render`）。`submit_name` に `auto_rough: true` を渡すと計画の人物から 3D の人形を置いてネームのレイヤーへ鉛筆のラフ線を自動で引く（手動なら `add_figure` の `panel_place` でもコマ内座標で置ける）。直すなら `submit_name` を `replace: true` で送り直す。よければ `mcp__genko__record_review`（`input_hash` は作業項目の値）。
- 承認の依頼はまとめて出す: ネームと作画は `pages` に複数のページ、設定画は `character_ids` に複数の人物を入れて 1 回で。
- `revise_page`: 人間の指示（`comments`）に従って `submit_name` を `replace: true` で送り直す。

## 人間が描いたアタリの画像から始めるとき

人間が紙や別のアプリで描いたネーム（アタリ）のスキャン・写真を取り込むときの手順。`import_name` は、人が描いて渡したアタリのためだけに使う（自分で作った絵は取り込まない）。
あなたが描くラフは、上の「ネームのラフを描く」のとおり線で描く。

- 人間が `import_name` か CLI でアタリを取り込むと、Genko がコマ割りを検出して提案にする（確定は人間）。
- `read_atari`: `mcp__genko__render`（`kind: "atari"`）でアタリを見て、手書きの台詞を読み、`mcp__genko__propose_lines` で提案する。
  位置は `box01`（アタリ画像の中の 0..1 の `[x, y, 幅, 高さ]`）で渡せる。縦書きの列の区切りは `\n`。台詞が無いページは
  `record_review`（`kind: "atari_lines"`）で知らせる。
- `atari_layout`: コマ割りの提案が無い（見つからなかった・却下された）。`mcp__genko__analyze_name` を `params` を変えて試すか、`ask_human`。
- `brief_panels`: 確定したコマごとに、アタリを見て指示（shot、angle、人物、動き、表情）を `apply_ops` の `set_panel` で書く。
- 提案を出したら `review_page` の場所を人間に知らせて、確定を待つ。

## 作画

作画はパイロットページ（ふつうは 1 ページ目）から始まる。パイロットページの作画が承認されると、絵柄（参照画像）と使う画像ツールが固定され、残りのページの依頼パックに入る。それまで他のページの作画は `next` に出ない。

- 絵柄はマンガの絵柄カタログ（https://manga.akiba.tokyo.jp）から選べる。`mcp__genko__style_catalog`（引数なし）で 1段目のジャンル、
  `style_id` でその絵柄の言葉と 1 つ下の段（`children`）が出る。どの段で止めてもよい。絵柄は本の印象を決めるので、
  `ask_human` で候補を見せて人に選んでもらい、`mcp__genko__use_style`（`style_id`、`commit: true`）で原稿に写す。
  以後の依頼パックの prompt・avoid・参照画像（`refs/style_catalog.png`）に入る。原稿の絵柄はサイトが変わっても変わらない。
  `style_catalog`（`project` だけ）で新しい版が出ているか（`newer`）が分かるが、写し直すのは人に確かめてから。
  白黒の絵柄はカラーの原稿（webtoon）には使われない。試しのページで絵柄が固定されたあとは人しか変えられない。
  人がサイトのページの URL（https://manga.akiba.tokyo.jp/n/…）を渡したら、そのまま `style_id` に入れてよい。
  同じ名前の絵柄が別の分類にあることがある。名前だけで指定されたら `style_catalog`（`title`）で重なりを調べ、分類（`path`）と
  id を人に確かめてから `use_style` する（`same_title_elsewhere`・警告 `style_same_title` が出たら必ず確かめる）。
  人が絵柄を変えたら、承認済みの設定画は前の絵柄のまま。描き直して承認を頼む。

- `make_sheet`: `mcp__genko__generation_request`（`character_id`）で設定画の依頼パックを受け取り、画像生成で作る。
  顔が正面を向いたアップを必ず入れる（承認時に顔の参照として切り出される）。画像を返された `inbox` のフォルダに保存し、
  `mcp__genko__import_images`（`request_id`、`images: [{file, origin}]`）で取り込む。取り込んだら人間に選んでもらう（承認を頼む）。
  要らなくなった自分の候補（取り込み直した・前の絵柄）は `apply_ops` の `withdraw_candidates`（`character_id`、`candidate_ids`）で
  承認箱から下げる。同じ画像を取り込み直すと、前の候補に顔の位置（`face_box01`）などが入り、候補は増えない。
- `gen_panel`: `mcp__genko__generation_request`（`page`, `frame_id`）で依頼パックを受け取る。参照画像（`files.references`）は大事な順に並んでいる。画像ツールが受けられる枚数が少ないときは前から渡す。
  1〜2 枚しか渡せないなら `files.references_sheet`（顔・設定画・絵柄の見本を並べた 1 枚。コマと同じ縦横比なので、出てくる絵の形もそろう）を渡す。
  - `request.prompt` は下書き。書き直してよいが、登場人物の見た目の記述（`characters[].tokens_en`）は言い換えない。
    `avoid` にあるもの（文字・フキダシ・効果音・署名・枠線、モノクロのページでは色も）は描かせない。
    `request.color` が true のページはカラーで、それ以外はモノクロ（グレースケール）で作る。
  - 参照画像（`files.references`: 設定画・顔・場所・`refs/style_pilot.png`）は、画像ツールが受け付けるなら必ず添える。
    `files.composition`（構図）と `files.pose`（人物の位置と向き）も参考として添えてよい。線をなぞらせる必要はない。
    `notes_for_agent` にマネキンの注記があるときは、`files.pose` の棒人形がポーズの指定。体の向きと手足の角度を合わせる。
  - コマに 3D の人形（`add_figure`・`add_head`・`add_hand`）があると `files.figures`（`guides/figures.png`: 黒地に人ごとの色の、
    陰とハイライトの付いた顔の無い人形。ページのカメラと光）と `files.regions`（`guides/regions.png`: 人ごとの単色の領域、黒は誰もいない所。
    同じ色・同じ順）が付き、`notes_for_agent` の最初に使い方が書かれる。画像ツールに 3D メッシュのポーズの制御があれば
    `guides/figures.png` を制御画像にする（例: PS5 AI Anima は `controlnet: lllite_3dpose`、`POST /api/inputs` で上げた id を
    `control_image_id`、`control_strength` 1、CFG 1）。出力の大きさは `request.control.px` ちょうど（制御画像と同じ）。
    2 人以上なら `guides/regions.png` を領域の制御（`lllite_regional`）にも渡す。参照画像として渡すときは `files.image_order` の順
    （1 枚なら figures、2 枚なら figures と references_sheet）。台本に 2 人以上いて 3D の人形が無いコマは regions だけ（台本の配置から）。
  - サイズは `size.suggested_px`。画像ツールが決まったサイズしか出せないときは `size.tool_sizes` の先頭を使う（切れる方向が書いてある）。
  - `keepout` の場所（台詞が入る）は静かに空けておく。プロンプトの下書きにも書いてある。
  - ふつうは 1 枚作り、`inbox` に保存して下の `take_panel_art` で取り込む。比べて選びたいときだけ 2〜4 枚作って一度に `import_images` する。
  - `origin` には `tool_id`（例 `openai:gpt-image-1`）、`model`、実際に使ったプロンプト（`prompt`）、`params`、添えた参照（`refs_used`）を書く。
- 複数人物のコマ（依頼パックに `steps` がある）: まず全員の構図で作って採用候補を決め、`report_regions` で人物ごとの領域を報告し、
  似ていない人物だけを `generation_request`（`mode: "inpaint"`、`parent` に採用候補、`focus_character` に人物 id）で一人ずつ直す。
- 顔だけ直す: `generation_request`（`mode: "inpaint"`、`parent`、`regions: ["face:<人物 id>"]`）。マスクの白い所だけを描き直させる。
- 全体を少し直す: `mode: "edit"` と `parent`、`instruction` に直す点。`source.png` を元画像として画像ツールに渡す。
- `import_pending`: 依頼済みで画像がまだのコマ。`inbox` に画像を置いて `import_images`。
- 標準の流れ: `mcp__genko__take_panel_art`（`request_id`、`image: {file, origin}`、人物のいるコマは `regions` または `"auto"`）で、
  取り込み → 採用 → 解像度が足りなければ拡大して採用し直し（`method: "genko_manga"` で白い縁取りの出ない線画拡大） → 顔と人物の位置の報告、を 1 回で行う。止まったら `stopped_at` に
  どの段かが入る。人の承認は別。1 ページ分をまとめて進める場合は **2 段階バッチ**（① まず最大の見せゴマ 1 コマだけ先に生成・採用してページの絵柄と隣接文脈を確定させ、② 続けて `mcp__genko__page_requests(only_pending: true)` で残り全コマの依頼パックを作ると、`guides/page_context.png` と `refs/previous_panel.png` が全後続コマに自動で入る。生成後は `mcp__genko__take_page_art` の `finish: true` で一括取り込み・仕上げ）が最も統一感が高い。
  画像ツール（`tool: "google:nano-banana"` などの内蔵プリセットも使える）が白い余白や縦横比の差を残したら `crop01`（`[x, y, 幅, 高さ]` または `"auto"`）で取り込む前に切り抜く（プロンプトにもトリミング安全領域の余白指示が自動で入る。`regions` の `box01` は切り抜いた後の絵の中。座標を目盛りで見るときは `render` の `kind: "grid01"`）。
  はみ出し（`overflow: true`、`overflow_pad_mm`、飛び出す辺を絞るなら `breakout_edges: ["top"]` など）のコマを枠線の手前にブチ抜くときは、`mcp__genko__derive`（`kind: "cutout"`）で前景を切り抜いた候補を作り（指定外の辺はコマ枠線で綺麗に切れ、枠外の孤立ノイズは自動で除かれる）、`adopt`（`above_frames: true`、`clip_to: "none"`）で置く。
  拡大しても本の解像度に届かないときは警告 `dpi_short` が出る。大きい画像で作り直すか、そのまま進めるかを決める。
- `review_candidates`（2 枚以上を比べるとき）: `mcp__genko__candidates`（metrics の `rank` が小さいほど目安が良い）と `mcp__genko__render`（`kind: "compare"`、`candidate_id`）で比べる。
  赤い線がネームの構図。構図がネームに合うか、人物が設定画に似ているか、手足の破綻、画内の文字、台詞の場所が空いているかを見て、
  `review_candidates`（`page` と `frame_id` も必須）で点数（0〜1）とメモを残し（人物のいるコマは `checks`: `likeness` 設定画に似ているか 0〜1・`hands` ok / broken / none・`text` 絵の中の文字 none / some・`cut` 顔や手が枠で切れる none / some も必須）、良いものを `mcp__genko__adopt`（`regions` も渡せば、拡大と位置の報告まで 1 回で済む）。どれも駄目なら直しの依頼を作る。
  1 コマ 8 枚・直し 2 巡を超えると、そのコマは人間の判断待ちになる。
- `report_regions`・`upscale_panel`: 作業項目に採用中の候補（`adopted`）と、ネームでの人物の目安（`figures`）が入っている。
  `inspect` を呼ばずに、絵で位置を確かめて `report_regions`、または `adopt`（`candidate_id` に `adopted`）で拡大し直す。
- `fix_panel`: 人間の指示（`comments`）どおりに直しの依頼を作る（`instruction` に指示を入れる）。絵を採用し直すとチケットは閉じる。
  絵ではない直し（台詞・線・効果など）なら `apply_ops` で直し、`mcp__genko__resolve_ticket`（`ticket_id` は `tickets` の値、`note` に何をしたか）で閉じる。
- `fix_page`: ネーム承認後のページへの人間の指示。`apply_ops` で直してから `resolve_ticket` で閉じる。閉じられるのは人からの直しの指示だけ（承認の依頼や質問は人が閉じる）。人は `genko studio reopen-ticket` で開き直せる。
- 効果の言葉: 「フラッシュ」は絵の上に放射線（ウニフラッシュ）を描く。「白で塗る」「ホワイトアウト」はコマを白で塗るので、絵のあるコマには入らない。
- 効果線と顔: `finish_page` は、報告された顔（`report_regions`）の手前で集中線・流線・フラッシュの線を止める（止まる所で細くなる）。
  顔を報告する前に置いた効果線にも、あとから同じ設定を足す。自分で置くときは `add_effect` / `edit_effect` の `params` に
  `avoid`（`[{"ellipse": [cx, cy, rx, ry]} | {"path": [[x, y], …]}]`、ページの mm）と、描く範囲を絞る `within`（`[[x, y], …]`）を渡せる。
- `report_regions`: 採用した絵の顔と人物の位置を `mcp__genko__report_regions` で報告する（`box01` は画像の中の 0..1 の `[x, y, 幅, 高さ]`）。
  人物がいない絵なら `apply_ops` の `record_review`（`kind: "regions"`、`frame_id`、`input_hash` に採用中の候補 id）。
- `upscale_panel`: 採用した絵が印刷の解像度に足りない。`mcp__genko__upscale`（`page`・`frame_id`、`method` は `inspect` の `upscalers`、既定 `genko`）で拡大した候補を作り、`adopt` で置き直す。
  画像ツールに高解像度化があれば `generation_request`（`mode: "upscale"`）でもよい。拡大しないなら `record_review`（`kind: "upscale"`、`input_hash` に採用中の候補 id）で理由を残す。
- `finish_page`: `mcp__genko__finish_page` を `commit: true` で呼ぶ（目・鼻・口にかかる台詞の移動、尾を報告した顔へ、効果・漫符・雨）。気になるときだけ先に `commit: false` で見る。
  話していない人の顔のほうが近い台詞は動かさず `suggest_move`（行き先の案 `to`）で知らせる。絵を見て、読み違えるなら `move_line` で動かす。
  漫符と雨は 1 つずつ別のレイヤー（`layer_id`）に入る。絵に同じ記号がもう描かれていたら、そのレイヤーだけ `delete_layer` で消す。
  報告した顔は、網点が薄くなって白く浮く。
- 採用した絵を差し替えると、ページは仕上げの前に戻り、顔の位置は古いものになる（`check` の `regions_stale`）。
  `report_regions` で送り直し、`finish_page` をやり直して、尾と記号を画像で確かめる。
- `check` の `cut_by_panel` は、報告した顔、または顔の報告のない人物が枠で切れている所。示された量だけ `set_placement` の `offset_mm` をずらす。
  顔が枠の中にある人物の体（足など）が切れるのは、ふつうの構図なので知らせない。
- op の鍵や型を間違えると、エラーにその op の書き方（と知らない鍵）が付く。
- コマは割る（`split_frame`・`cut_frame`）ほかに、描いて作れる: `add_frame`（`rect: [x, y, 幅, 高さ]` か `points`）。
  最初に描いたコマは基本枠と入れ替わる。`delete_frame` で 1 つだけ消せる（ほかはそのまま）。
  角を丸くするのは `set_frame` の `corner_mm`（半径 mm）。
- `add_stroke` の線の描き味: `taper_in_mm`・`taper_out_mm`（入り・抜きの長さ）、`pressure_opacity`（弱い筆圧で薄く）、
  `stabilize_speed`（速い所ほど補正）、`post_fit`（この mm までのゆれを除いて曲線に置き換え）。
- 塗りつぶし（`fill`）: `tolerance`（色の誤差 0〜100、大きいほどうすい線を越える）、`expand_mm`（線の下へ広げる）、
  `ignore: ["draft", "text"]`（下描き・台詞を壁にしない）。`fill_enclosed`（`poly`）は囲んだ中の線で閉じた所だけを塗る。
- `add_stroke` の `snap_lines_mm`: 線の端が、その距離までの近い線にくっつく（形を閉じる・線をつなぐ）。
  `erase` の `texture`（soft / rough）と `snap_ruler`（定規に沿って消す）。
- フキダシ: style の `line_rgb`・`fill_rgb`・`fill_opacity`（線と中の色）、`text_dx_mm`・`text_dy_mm`（文字だけずらす）。
  しっぽの `vias`（折れ線の角）、`width_mm`、`kind`（`wedge`・`straight`・`zigzag`・`fade`・`bubbles`・`inward`）、`fillet_mm`（付け根の丸み）。
  `cut_balloon`（`points`、`width_mm`）でフキダシの一部を削る。形の選び方は下の「フキダシの形を選ぶ」。
- 写植: 台詞の書き方 `{#3060c0|…}`（色）・`{×1.3|…}`（大きさ）・`{縦中横|12}`。style の `align: "justify"`（均等）、
  `ruby_scale`・`mono_ruby`、`below_layer`（そのレイヤーの下に描く）。
- 描いた線の直し: `trace_edit`（`action` widen / narrow / redraw / redraw_width / join / simplify、`points` はなぞった線）。
  1 点の太さは `vector_edit`（`action: set_pressure`、`index`、`pressure`）。
- ペン入れと新しいペン・ペイントのレイヤーの線は、描き始めたコマの中だけに出る（`panel_each`）。
  コマをまたいで引く線は、そのレイヤーを `set_layer panel_each: false` にする。
  `tail_hidden` は尾がフキダシの中に埋もれている所（`move_line` で大きさを変えると尾は外へ出し直される）。
- 取り込んだ絵のレイヤーにも `set_layer_mask`・`paint_mask` で範囲を付けられる。
- 線をくっきりさせたいコマは `mcp__genko__derive`（`kind: "lineart"`）で採用中の絵から線を抜き出し、`adopt`（`to: "ink"`）で絵の上に置く。
  モノクロの原稿では、グレーの絵は印刷のときに Genko が網点に変える（`set_finish` の `preset: "manga_rich"` や `mode: "continuous"` / `"grayscale"`、`descreen: "guided"`、`hysteresis: true`、`mask_mode: "grabcut"` で豊かな階調と細線の保持を選べる）。画像はグレースケールで、トーンを描き込みすぎずに作る。
- 効果音はネーム計画の台詞で `balloon: "sfx"` にする（Genko が大きな縁取り文字で描く。画像に描かせない。ネーム計画の `lines[]` に `rotate_deg`・`arc`・`scale`・`outline_mm` を添えると、傾き・弧の反り・大きさ・白フチ抜きまで一度に組める）。
- ネーム計画（`name_plan@1`）の `lines[]` では全フキダシ形状（`none`・`flash`・`cloud`・`box`・`heart`・`star`・`flower`・`diamond` 等）に加え、連結 `group`・`ruby_runs`・`emphasis_runs`・`style_runs`・`fill_tone`・`diamond_breaks: true`（楕円に合わせたひし形自動改行）・`auto_tcy: true`（`！？` や 2 桁数字の自動縦中横）・`pinned: true`（`finish_page` 再実行時の移動防止）を直接指定できる。台詞をあとから `edit_line` で書き換えるときは `auto_fit: true` を付けるとフキダシの大きさが自動で再計算される。
- 断ち切り（`bleed: true`）のコマで端の人物や小物が裁ち落としで切れるのを防ぐには `mcp__genko__take_panel_art` に `trim_safe: true`（または `crop01: "trim_safe"`）を渡す。場所の左右反転や机の向き破綻を防ぐには企画書の `locations[].spatial`（`north`・`east`・`south`・`west`・`furniture_facing`）とネームの `panels[].camera_facing`、小物の員数維持には `panels[].props_state`、手引きペン風のコマ枠線には `border_style: "hand_pen"` / `"maru_pen"` を使う。
- 台詞の見た目は `apply_ops` の `edit_line` で直せる: `balloon`（speech・capsule・rounded・box・polygon・cloud・thought・shout・electric・flash・whisper・narration・dotted_box・tone_box・fancy_box・heart・star・flower・diamond・sfx・none）、`style`（`font`: antique・gothic・mincho・maru・hand・sfx・sfx_pop と、`inspect` の fonts にあるほかの書体、`size_mm`、`outline_mm`、`pinned` など）、`tails`（`[{to, via}]`、曲がったしっぽ・複数）。人間が直した見た目は変えない。

## フキダシの形を選ぶ

フキダシはどれも同じ今風の線（真の楕円・同じ太さの線・輪郭から伸びるしっぽ）で描かれる。声に合う形を `add_line`・`edit_line` の `balloon`・`style`・`tails` で選ぶ。

形は箱（`x_mm`・`y_mm`・`w_mm`・`h_mm`）に合わせて描かれ、文字の向きでは決まらない。大きさを省いた `add_line` の箱は 40×20 mm。`edit_line` は箱を変えないので、形を変えたら `move_line` の `w_mm`・`h_mm` で言葉に合う箱にする（`propose_lines` に `x_mm`・`y_mm` だけを出せば、箱は言葉に合わせて決まる）。

| 声 | `balloon` | `style`・`tails` |
|---|---|---|
| ふつうの会話 | `speech` | そのまま |
| 1 列の短い台詞（「そうなんだ」） | `capsule` | 箱の長い辺が長い辺になる（縦長の箱なら縦長）。縦書き 1 列の目安: `w_mm` 9.5、`h_mm` 字数×5＋4。横書きの 1 行なら幅と高さを入れ替える |
| 説明・落ち着いた声 | `rounded` | `corner_mm`（角の丸み 0〜50。0 で四角）、`squircle: true`（ふっくら） |
| 心の声 | `thought`（楕円に泡が続く） | 雲の形にするなら `cloud` に `tails: [{to, kind: "bubbles"}]` |
| 叫び・驚き | `shout` | `spike_alt: 0.5`（0〜0.8。トゲを 1 本おきに短く）、`spikes` 6〜80、`spike_depth` 0.05〜0.6 |
| ささやき・小声 | `whisper`（破線） | `dash_mm`（破線の 1 本の長さ 0.2〜10。長いほど弱い声） |
| 機械の声・放送・通信 | `polygon` | `sides` 5〜12（既定 8、六角形は 6）。箱の目安: 言葉の縦横に 1.5 mm を足して 1.4 倍（六角形は 1.5 倍）。電話・テレビは `electric` |
| ナレーション・場面の説明 | `narration` | しっぽは付けない。人物の説明や独白は `box` |
| ふるえる声・おびえた声 | `speech`（`rounded`・`box`・`capsule` でも） | `wave_mm: 0.4`（0〜3。線が細かく波打つ） |
| コマの外にいる人の声 | 元の形のまま | `tails: [{to, kind: "inward"}]`（フキダシに切れ込むしっぽ。`to` はフキダシの中、話し手のいる側の縁の近く） |
| 重い声・不気味な声（ベタに白抜き） | `speech`・`shout`・`flash` | `fill_rgb: [0, 0, 0]`、`line_rgb: [0, 0, 0]`、`rgb: [255, 255, 255]` |
| 甘い声・好きな気持ち | `heart` | 箱はほぼ正方形（横÷縦 0.95〜1.35）。言葉の縦横のおよそ 2 倍 |
| はしゃぐ声・うれしい声 | `star` | `points` 4〜12（先の数。既定 5）、`spike_depth`（先の深さ。既定 0.38）。言葉の縦横のおよそ 2〜2.4 倍 |
| きらめくひとこと（キラッ） | `star` | `points: 4`、`spike_depth: 0.6` |
| やわらかい声・明るい気持ち | `flower` | `points` 4〜12（花びらの数。既定 6） |
| 冷たいひとこと・テレパシー・機械の声 | `diamond` | `corner_mm: 0` で尖った角。言葉の縦横のおよそ 2 倍 |
| ホラー・溶けるような声 | 元の形のまま（`speech`・`box` など） | `drip_mm`（しずくの長さ 0〜30。箱の下のその分がしずくになるので、箱をその分だけ高くする）、`drips`（数）、`drip_width_mm`（太さ）、`drip_seed`（並び。番号を変えると別の並び）。ベタにすると黒いしずく |
| 手描きの勢い・G ペンや筆の線 | どの形でも | `pen_swell`（強弱 0〜0.9。0.5 くらい）、`pen_taper`（入り抜き 0〜1。0.6 くらい）、`pen_angle`（太い側の向き。既定 45 で右下）、`pen_strokes`（丸い形を何筆で描くか） |
| 暗い気持ち・沈んだ声・回想 | どの形でも | `fill_tone: {density, to}`（中のトーン。`to` で濃さが変わるグラデーションのトーン。例 `{density: 0.05, to: 0.5}`） |

- 強調は `double: true`（二重線）か `border_mm`（線の太さ。0 で線なし）。しっぽの付け根の丸みは `fillet_mm`（0〜20。0 で角）。
- しっぽは話し手の口へ向ける（`to`）。曲げるときは `via`。2 人が同時に言う台詞は `tails` に 2 本。
- 人が画面で選ぶ「フキダシ」パレットの形も、同じ `balloon`・`style`・`tails` の組み合わせでできている。
- 600 dpi の白黒の原稿では、中のトーンは 60 線（`lpi`）なら濃さ 0.04〜0.9、85 線なら 0.07〜0.85 にする（薄すぎると点が飛び、濃すぎると白がつぶれる。解像度が低いほど薄い側が狭く、350 dpi・60 線なら 0.09 から。外れると点検 `balloon_tone_light`・`balloon_tone_dark` が知らせる）。グラデーションにするのは `fill_tone` の `to`。`fill_gradient`（塗りの色のなめらかなグラデーション）はカラーの原稿向けで、白黒の原稿では印刷のときに白か黒になる。
- 形に関係のない鍵は受け取って何もしない（楕円の `points`、手で描いた形の `drip_mm` など）。記号の形はネームの計画の `balloon` には書けない。ネームのあとで `edit_line` で変える。

## 人と同じ道具で描く・直す

人が画面でできることは、`mcp__genko__apply_ops` の op で全部できる。エラーがあれば何も書かずに返るので、そのまま `commit: true` でよい。
- op の名前の一覧は `mcp__genko__inspect`（`target: "ops"`）、引数の形は同じく `op` に名前（カンマ区切りで複数）を渡して引く。
- ページ・レイヤー・線と塗り・ブラシ・線の編集・変形・コマ・文字・フキダシ・効果線・定規・素材・3D・本（表紙・帯・作品の結合）・
  アニメーション・PSD の読み込み・図形・範囲の使い方の詳しい説明は `inspect`（`target: "drawing"`）で必要なときに読む。
- 調べる: `inspect` の `snapshot`（レイヤーと台詞の今の設定。`page` でそのページだけ）、`materials`・`fonts`・`brushes`・`plugins`。
- 見る: `mcp__genko__render`（`mode: print` は印刷と同じ見え方、`layer_id` はそのレイヤーだけ）。
- 点検: `mcp__genko__check`（人の「入稿前の点検」と同じ一覧）。取り消し: `mcp__genko__undo`（自分の最後の変更だけ）。
- 書き出し: `mcp__genko__export`（`format` の既定は png、`dpi` の既定は 300。ほかの形式は人に頼まれたときだけ）。承認は要らない。書き出し先は原稿の `exports/`。
  時間がかかると `job` が返るので、`mcp__genko__export_status`（`job`。最大 60 秒、終わるまで待ってから返す）で結果を取る。

## 承認を頼む

`waiting_for` の内容ごとに `mcp__genko__request_approval` を 1 回出す。

- `name` / `art`: `gate` と `pages`。
- `sheet`: `gate: "sheet"` と `character_id`。候補が複数あれば `note` におすすめを書く。
- `export`: 全ページの仕上げが済んだら、`mcp__genko__preflight` で止めている理由を確かめ、`mcp__genko__export_proof` で校正を出してから依頼する。

依頼を出したら `mcp__genko__review_page` で確認ページ（review.html）を作り、その場所（`path`）と何を見てほしいかを、
メッセージで人間に知らせる。review.html は絵を中に入れた 1 ファイルなので、そのまま渡す（zip にまとめない）。承認するのは人間で、Genko アプリの承認箱（または確認ページにあるコマンド）で行う。

チャットでの承認: 人がチャットではっきり承認したら、`mcp__genko__record_chat_approval`（`gate`・`pages` か `character_id` と
`candidate_id`・`message` に人の言葉をそのまま・`person` にチャットでのその人の名前）で人の名前で記録する。許可や設定は要らない。
人がその原稿で止めていれば `chat_approval_off` が返るので、承認箱で承認してもらうよう伝える。止めた設定を AI が戻さない。
承認のためのシェルのコマンドやスクリプトを人に流させない。

## してはいけないこと

- 人がはっきり承認していないのに承認を記録しない（`record_chat_approval` は人の言葉があるときだけ）。
- 人間が承認したページのコマ割りを変えない。直す必要があれば人間に頼む。（`cut_frame`・`move_gutter`・`set_frame` の `poly` も同じ）
- 人間が描いた線・塗り（`fill`・`fill_area`・`transform_area`・`delete_area`・`paste`・`reshape_stroke` で触れるもの）を、頼まれずに動かしたり消したりしない。
- 人間が固定した欄（pinned）・人間が描いた領域・承認済みの設定画を変えようとしない。
- 台詞や効果音を「絵の中の文字」として描かせない。文字は Genko が描く。
- 画像のバイト列を道具の引数に書かない。画像はファイル（`inbox`）かアップロードで渡す。
- 正式な書き出し（書き出しの承認として記録するもの）はしない。それは人間だけ。`export` で各形式に書き出して見せるのはよい。
