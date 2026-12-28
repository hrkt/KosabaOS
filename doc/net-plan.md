# ローカルネットワーク対応の段階計画（krane 実機・QEMU 共通）

2026-12-28 作成。Lenovo IdeaPad Duet（`krane` / MT8183）実機で「SimpleFB 表示 → キーボード入力 → `iwac` で Hello World」の最初のマイルストーンを越えたあと、ローカルネットワークへ接続するまでの設計・実装ステップのメモ。

関連メモ:
- `doc/krane-boot.md`（krane 実機の起動・USB イメージ手順）
- `doc/qemu-net.md`（QEMU シリアルを TCP に出す既存手順）
- `doc/host-bridge-design.md`（Web デモ用の `KHB1` ホストブリッジ）

---

## 1. 方針: 内蔵 Wi-Fi ではなく USB 経由（xHCI 共有）から始める

- **内蔵 Wi-Fi は後回し**:
  - 実機内蔵 Wi-Fi は SDIO ホストドライバ＋数百 KB のファームウェア転送＋802.11 MLME＋WPA2/WPA3（EAPOL 4-way handshake / AES-CCMP 等）が必要で、OS 本体級の別プロジェクトになる。
- **キーボードと土台が同じ**:
  - IdeaPad Duet の脱着ポゴピンキーボードも、USB-C ハブ経由の外付けキーボードも、どちらも **MT8183 の USB ホスト（xHCI）** の上に乗る。
  - 最初のマイルストーン（キーボード入力）で作る最小 xHCI ドライバ（Control / Interrupt 転送）に **Bulk 転送** を足すだけで、そのまま USB ネットワークの物理層・L2 層が手に入る。
- **スタック本体は QEMU（`virtio-net`）で先行開発する**:
  - IPv4 / ARP / ICMP / UDP / DHCP / TCP はアーキ・ボード非依存なので `kernel/common/net/` に置き、QEMU 上の `virtio-net`（既存の `virtio-blk` と同じ virtqueue 構成）で先に自動テスト付きで仕上げる。実機では L2 ドライバの差し替えだけで動く構成にする。

---

## 2. ハードウェア I/F の選択肢（krane 実機）

| ルート | 使うデバイス | 特徴 | 向いている用途 |
|---|---|---|---|
| **ルート A（本命）** | USB-C ハブ＋**USB 有線 LAN（CDC-ECM）**（または母艦 PC / ラズパイの USB ガジェット `g_ether`） | 標準 USB クラス仕様だけで Ethernet フレーム（L2）を送受信（Bulk IN / OUT の 2 本）。ベンダー独自レジスタがほぼ不要 | 家庭用ルーターや母艦と普通の LAN ケーブルで繋ぐ |
| **ルート B（最短）** | USB シリアル（CDC-ACM）＋ **SLIP（RFC 1055）** | Ethernet も ARP も不要（SLIP は約 50 行）。母艦 Linux の `slattach` で即 IPv4 リンクになる | まずは母艦 PC と 1 対 1 で最速に IP 疎通したいとき |
| **ルート C（将来）** | 内蔵 Wi-Fi（SDIO） | ファームウェア＋802.11＋WPA2 が必要 | TCP/IP が枯れた後の遠い将来枠 |

※ 実機用アダプタを用意する場合は、Linux / macOS でドライバ不要とされる **CDC-ECM 対応の USB-Ethernet アダプタ**（または USB-C ハブ一体型で CDC-ECM / RTL8152 / AX88179 系のもの）を選ぶと詰まりにくい。

---

## 3. 抽象境界（`struct netdev`）

既存の `blkdev.h` と同じ流儀で、`kernel/common/netdev.h` に最小の NIC 抽象を置く:

- `mac[6]`: MAC アドレス（SLIP のような L3 直結デバイスはフラグで L2 をバイパス）
- `send(dev, buf, len)`: 1 フレーム送信（まずはポーリング完了でも可）
- `recv(dev, buf, cap)`: 受信フレームがあれば長さを返し、無ければ 0（ポーリングまたは割り込みリング）

これにより、下のドライバ（QEMU `virtio-net` / krane USB CDC-ECM / 将来の実機 NIC）と上のプロトコルスタック（`kernel/common/net/`）を完全に分離できる。

---

## 4. 段階的実装ステップ

### 段 0: 実機ファーストマイルストーン（前提）
- `krane` 実機で SimpleFB 表示＋MT8183 xHCI（Control / Interrupt 転送）＋USB HID キーボード入力。
- `nish` から `iwac` を動かして Hello World のコンパイル＆実行を確認。
- この時点で USB ホストの初期化・エンドポイント管理・割り込み／ポーリングの土台が揃う。

### 段 1: L2 フレーム送受信（QEMU `virtio-net` ＋ krane USB CDC-ECM）
- **QEMU 側**: `kernel/boards/virt/`・`kernel/boards/arm64-virt/` に `virtio_net.c` を追加（DeviceID = 1、既存の `virtio_blk.c` の virtqueue 実装を流用）。QEMU の `-netdev user` / `-netdev socket` でホストからテスト可能にする。
- **krane 側**: MT8183 xHCI に Bulk IN / Bulk OUT 転送を追加し、`usb_ecm.c`（CDC-ECM クラスドライバ）で Ethernet フレームを送受信する。
- **ゴール**: ブロードキャスト（ARP 等）のフレームを受信して MAC・EtherType をダンプできる。

### 段 2: 最小 IPv4 ＋ ARP ＋ ICMP（`ping` 疎通）
- 最初は固定 IP（例: `192.168.1.50/24`、ゲートウェイ指定）で DHCP なし。
- `kernel/common/net/` に以下を実装:
  - Ethernet フレーム振り分け（`0x0806` ARP / `0x0800` IPv4）
  - **ARP**: 応答（ARP Reply）＋小さいキャッシュ表（8〜16 エントリ）＋問い合わせ（ARP Request）
  - **IPv4**: ヘッダ検証・チェックサム・ルーティング（同一サブネット直接 / それ以外はデフォルト GW）
  - **ICMP**: Echo Reply（受信応答）＋ Echo Request（送信）
- **ゴール**: 母艦から `ping 192.168.1.50` が返り、KosabaOS の `ping` コマンドからも母艦へ届く。

### 段 3: UDP ＋ DHCP ＋ 簡易ファイル転送（実機開発の高速化）
- **UDP**: 8 バイトヘッダ・チェックサム（IPv4 では送信省略も可だが検証含め実装）。
- **DHCP クライアント**: UDP 67/68 で DISCOVER → OFFER → REQUEST → ACK の 4 パケット。ケーブルを挿すだけで自動 IP・サブネット・GW・DNS 取得。
- **簡易ファイル転送（TFTP クライアント、または母艦 Python スクリプト相手の UDP 転送）**:
  - USB メモリを抜き差しせずに、母艦でビルドした `.elf` や `.c` ソースを 1 秒で実機の `/tmp` / `/mnt/sd` へ送り込めるようにする。
- **DNS クライアント（任意）**: UDP 53 で A レコード 1 件だけ引く最小実装。

### 段 4: 最小 TCP ＋ ユーザー空間 I/F ＋ ローカル HTTP 取得
- **最小 TCP 状態機械**（`CLOSED` / `SYN_SENT` / `ESTABLISHED` / `FIN_WAIT` / `CLOSE_WAIT` / `LAST_ACK`）:
  - 3-way handshake、固定ウィンドウでの送受信、単純な再送タイマ、FIN / RST 処理。
  - SACK・ウィンドウサイズスケーリング・高度な輻輳制御は後回し。
- **ユーザー空間への出し方（着手時に選択）**:
  - **案 A（POSIX ソケット）**: 既存の `fd` / VFS 基盤に `socket` / `connect` / `bind` / `listen` / `accept` / `sendto` / `recvfrom` を追加（IwaC 移植プログラムと親和性が高い）。
  - **案 B（Plan 9 風 `/net/tcp`）**: `open` / `read` / `write` だけで扱い、システムコール追加を最小化。
- **ゴール**: 母艦の `python3 -m http.server` から `http://192.168.x.x:8000/hello.c` を取得し、実機上の `iwac` でそのままコンパイル＆実行する。

---

## 5. さらに先（スコープ外だが覚えておくこと）

- **HTTPS / TLS 1.3**: 外部インターネットへ直接繋ぐには X25519 + AES-GCM (または ChaCha20-Poly1305) + SHA-256 + X.509 検証が必要。ローカル用途では平文 HTTP または母艦にローカル中継プロキシを置く構成で十分実用になるため、TLS 本体は別プロジェクト枠とする。
- **テスト自動化**: 段 1〜4 のプロトコルスタックは QEMU（`-netdev user` または Python のローカル UDP/TCP テストサーバ相手）で `tests/host/test.sh` のシナリオとして回帰テストを組めるようにする。
