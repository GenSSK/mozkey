# Zenz live correction on macOS

このドキュメントは、Windows 専用だった **Zenz ライブ補正** を macOS へ移植した構成と、
同梱ランタイムの再生成手順、インストール時の注意点をまとめたものです。

開発者の arm64 Mac（macOS 26.x, Apple Silicon）で動作確認済みです。公開リリースとしての
配布物・他環境での検証はまだありません。

## 構成（Windows との対応）

変換ロジック本体（`zenz_live_corrector` / `zenz_output_validator` / `zenz_prompt_builder` /
`zenz_context_sanitizer` / `zenz_feedback_store`）と wire protocol は OS 非依存で、Windows と
共通です。プラットフォーム差は **transport と scorer プロセス** だけです。

| 部位 | Windows | macOS |
| --- | --- | --- |
| client | `ZenzNamedPipeClient`（名前付きパイプ） | `ZenzLocalSocketClient`（AF_UNIX ソケット） |
| client 選択 | `session.cc` の `EnsureZenzLiveCorrector()` を `#if defined(_WIN32)` で分岐 | 同左（非 Windows で socket client） |
| scorer | `zenz_scorer/main.cc`（Win32: 名前付きパイプ + WinHTTP + BCrypt + CreateProcess） | `zenz_scorer/main_posix.cc`（AF_UNIX + 生 socket HTTP + getentropy + posix_spawn） |
| IPC ソケット | `\\.\pipe\mozc_zenz_scorer` | `/tmp/mozc_zenz_scorer.<uid>.sock`（client/scorer が getuid で同一算出。config の Windows 形式 pipe 名は無視） |
| scorer 起動 | client が見つからなければ自動起動 | 同左（`OpenSocketWithAutoLaunch` が `posix_spawn`、throttle 付き） |

データフロー（macOS）:

```
mozc_server (= MozcConverter.app)
  └─ ZenzLocalSocketClient ──(AF_UNIX /tmp/mozc_zenz_scorer.<uid>.sock)──>
       mozc_zenz_scorer ──(127.0.0.1 HTTP /completion, random port + api-key)──>
         llama-server + zenz GGUF（Metal 推論）
```

wire protocol（`ZenzWireRequestHeader` / `ZenzWireResponseHeader`, magic `ZNZ1`）は Windows と
同一バイト列です。

## バンドル同梱（自己完結 .pkg）

`Mozc.app/Contents/Resources/zenz/` にランタイム一式を同梱します（`//mac:mozc_macos` の
`additional_contents`）。

```
Mozc.app/Contents/Resources/zenz/
  mozc_zenz_scorer            # //zenz_scorer:mozc_zenz_scorer（Bazel ビルド）
  llama-server                # OpenSSL/curl 無しビルド, rpath=@loader_path, ad-hoc 署名
  lib*.dylib                  # ggml / llama ランタイム（実体9個, ad-hoc 署名）
  models/zenz-v3.2-small-Q5_K_M.gguf
  licenses/                   # THIRD_PARTY_NOTICES ほか
```

パス解決:

- client は自プロセス（MozcConverter）の実行パスから外側 `.../Contents/Resources/` を求め、
  `zenz/mozc_zenz_scorer` を `posix_spawn`（`--socket <上記ソケット>` を渡す）。
- scorer は自身の実行ディレクトリ相対で `llama-server` と `models/zenz-v3.2-small-Q5_K_M.gguf`
  を解決（`MOZC_ZENZ_LLAMA_SERVER` / `MOZC_ZENZ_MODEL` / `MOZC_ZENZ_SCORER` 環境変数でも上書き可）。

dev パス（ユーザの llama.cpp など）には一切依存しません。

## オフライン

Windows と同じく、localhost のみ。scorer は `llama-server` を `127.0.0.1` のランダム高位ポートで
起動し、ランダム API key で `/completion` を叩くだけです。外部ネットワークには出ません。
（CI のオフライン検査は Windows バイナリ対象。macOS scorer も localhost 限定を維持します。）

## ランタイムの再生成手順

同梱バイナリ/dylib/model は **リポジトリに commit しません**（`src/mac/zenz_runtime/.gitignore`）。
`BUILD.bazel` と `licenses/` のみ追跡します。ローカルで以下のように再生成します。

### 1. llama-server を OpenSSL/curl 無しでビルド

Homebrew の OpenSSL 依存を外すと、同梱 dylib が自前ビルド群だけになり relocate が単純になります。

```bash
cd <your llama.cpp>
cmake -S . -B build-nossl \
  -DCMAKE_BUILD_TYPE=Release -DGGML_METAL=ON \
  -DLLAMA_OPENSSL=OFF -DLLAMA_CURL=OFF \
  -DLLAMA_BUILD_SERVER=ON -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF
cmake --build build-nossl --target llama-server -j
```

### 2. GGUF の pre-tokenizer を書き換え

Zenz GGUF（`Miwa-Keita/zenz-v3.2-small-gguf`）は `tokenizer.ggml.pre = "gpt2-small-japanese-char"`
を持ち、mainline llama.cpp は未対応で load 失敗します。モデルは元々 `tokenizer.ggml.model = gpt2`
なので、`pre` を **`gpt-2`**（ハイフン必須）に書き換えるだけで mainline が読めます。

```bash
python gguf-py/gguf/scripts/gguf_new_metadata.py \
  ggml-model-Q5_K_M.gguf zenz-v3.2-small-Q5_K_M.gguf --pre-tokenizer gpt-2 --force
```

### 3. `src/mac/zenz_runtime/` へ配置・relocate・署名

- `llama-server` と、参照される dylib（`libggml{,-base,-blas,-cpu,-metal}.0.dylib`,
  `libllama.0.dylib`, `libllama-common.0.dylib`, `libllama-server-impl.dylib`, `libmtmd.0.dylib`）を
  **実体ファイル**として配置（symlink は Bazel/rules_apple 対策で平坦化）。
- `llama-server` の rpath を `@loader_path` に:
  `install_name_tool -delete_rpath <build-nossl/bin> llama-server; install_name_tool -add_rpath @loader_path llama-server`
- 全実行物を ad-hoc 署名: `codesign -f -s - <llama-server と全 dylib>`
- 書き換えた GGUF を `models/zenz-v3.2-small-Q5_K_M.gguf` に配置。

scorer（`mozc_zenz_scorer`）は Bazel が `//zenz_scorer:mozc_zenz_scorer` からビルドし、リンカが
ad-hoc 署名します。

### 4. パッケージビルド

```bash
cd src
bazelisk build package --config oss_macos --config release_build
# → bazel-bin/mac/Mozc.pkg
```

## インストール時の注意（macOS 14+ / Launch Constraint）

macOS は launchd 経由起動時にコード署名モニタで cdhash を検証します。**署名済み Mozc を
その場で上書き更新（in-place upgrade）した直後**は、Converter の LaunchAgent が旧 cdhash の
まま登録されており、新バイナリの launchd 起動を **Launch Constraint Violation (SIGKILL)** で
拒否します（→ かな変換不能・ローマ字素通り）。`killall` では解消しません。

対処は次のいずれか:

- **ログアウト/ログイン、または再起動**（LaunchAgent が新 cdhash で再登録される）。
- `src/mac/installer/postflight_template.sh` が、console ユーザの gui ドメインで
  `org.mozc.inputmethod.Japanese.Converter` / `.Renderer` を
  `launchctl asuser <uid> launchctl bootout`→`bootstrap` し直すので、**postflight 入りの
  pkg なら上書き更新でも再起動不要**になる想定です。

## 関連ファイル

- `src/zenz_scorer/main_posix.cc` — POSIX scorer
- `src/session/zenz_local_socket_client.{h,cc}` — AF_UNIX client + auto-launch
- `src/session/session.cc` — `EnsureZenzLiveCorrector()` の OS 別分岐
- `src/zenz_scorer/BUILD.bazel` — `select()` で Windows=main.cc / 他=main_posix.cc
- `src/mac/zenz_runtime/` — 同梱ランタイム（BUILD + licenses のみ追跡）
- `src/mac/BUILD.bazel` — `mozc_macos_application` の `additional_contents`
- `src/mac/installer/postflight_template.sh` — LaunchAgent 再登録
