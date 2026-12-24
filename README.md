# 《妙語說書人 Dixit Online》使用手冊

**組別**：第六組（王屹閎 113550169、蕭立喆 113550106）  
**指導教授**：嚴力行 教授（Prof. Li-Hsing Yen）  
**開發語言**：純 C11（POSIX Socket + `select()` + `pthread`，圖片視窗版另搭 GTK 3 繪圖介面）

---

## 1. 專案簡介與核心特色

本專案實作多人線上版《妙語說書人（Dixit Online）》，採用 **Stateful Server & Stateful Client** 與 **Dialog Control** 架構：

- **純 C 網路核心**：Server 與 Client 通訊皆以純 C POSIX Socket、`select()` 多工與 `pthread`（計時防呆／GUI 接收執行緒）實作，支援多房間並行與即時聊天。
- **三種遊玩介面**：
  1. **文字指令版（`client` + `server`）**：使用 600 個繁體中文詞語牌，支援完整指令與雙端防呆。
  2. **方向鍵互動版（`new_client` + `server`）**：支援在出題、選牌、投票階段直接按 `↑` / `↓` + `Enter` 選牌，免手動輸入指令。
  3. **海綿寶寶圖片版（`gui_client` + `gui_server`）**：在文字大廳輸入 `/gui`（或加上 `--gui` 參數／修改 `DEFAULT_GUI_MODE`）開啟 GTK 3 視窗，以海綿寶寶影格圖片當作卡牌，透過點擊圖片與對話框遊玩，右側即時顯示分數看板（自己的分數置頂標記）。
- **嚴格模式隔離**：圖片房間（`GUI_` 前綴）與普通文字房間互不相通，各自使用獨立牌庫與存檔。

---

## 2. 檔案結構總覽

| 檔案／目錄 | 說明 |
| :--- | :--- |
| `protocol.h` | 共用常數、`GameState` 與 `MessageType` 通訊協定代碼定義 |
| `server.c` | 文字版 Stateful Server（`select()` + `pthread` 計時防呆 + 存讀檔 + 斷線處理） |
| `client.c` | 文字指令版 Stateful Client（本地手牌／詞語池防呆、投票階段顯示描述） |
| `new_client.c` | 方向鍵互動版 Client（`termios` 非規範模式，`↑`/`↓` 選牌，非 TTY 自動退回 `fgets`） |
| `gui_server.c` | 雙牌庫 Server（同時支援文字房間與海綿寶寶圖片房間，並廣播即時分數看板） |
| `gui_client.c` | 文字 + GTK 3 雙模式 Client（大廳 `/gui` 切換、POSIX `pthread` + `select` 接收） |
| `makefile` | 一鍵編譯 `server`、`client`、`new_client`、`gui_server`、`gui_client` |
| `words.txt` | 600 個不重複繁體中文詞語資料庫 |
| `request.txt` | 編譯與執行環境所需套件清單 |
| `run_test.sh` | 一鍵啟動 **1 Server + 3 Clients**（`tmux` 四窗格，支援文字版／方向鍵版／圖片版） |
| `asset/download_spongebob_frames.py` | 從 `everyfra.me` 每 20 幀下載 1 張海綿寶寶影格圖片的工具腳本 |
| `demo_simulation.py` | 自動化端到端測試腳本 |

---

## 3. 環境安裝與素材準備

> 本專案使用 Linux POSIX Socket、`<termios.h>` 與 GTK 3，在 Windows 上請使用 **WSL (Ubuntu 22.04+)** 或原生 Linux 環境。

### 3.1 安裝系統與編譯套件

```bash
sudo apt-get update && sudo apt-get install -y build-essential libgtk-3-dev pkg-config fonts-noto-cjk tmux unzip
```

### 3.2 準備海綿寶寶圖片素材（僅圖片模式需要）

因圖片集體積約 `1.2 GB` 未直接納入 Git，請使用以下任一方式取得並放置於 `asset/spongebob_frames/`：

- **方式 A（執行下載腳本）**：
  ```bash
  pip3 install requests
  python3 asset/download_spongebob_frames.py
  ```
- **方式 B（從雲端硬碟下載壓縮包 `spongebob_frames.zip`）**：
  將 `spongebob_frames.zip` 解壓縮至專案根目錄（確保路徑為 `asset/spongebob_frames/*.jpg`）。

---

## 4. 編譯方式

在專案目錄下執行：

```bash
make
```

成功後會產生 5 個執行檔：`server`、`client`、`new_client`、`gui_server`、`gui_client`。

---

## 5. 啟動與連線教學

### 5.1 一鍵啟動 1 Server + 3 Clients（推薦）

```bash
./run_test.sh          # 互動選單選擇模式
./run_test.sh cli      # 文字指令版 (server + 3 個 client)
./run_test.sh new      # 方向鍵互動版 (server + 3 個 new_client)
./run_test.sh gui      # 海綿寶寶圖片版 (gui_server + 3 個 gui_client --gui)
```

> 亦可自訂 Port 與回合限時秒數，例如：`./run_test.sh gui 8888 60`。在 `tmux` 四窗格中可使用滑鼠點擊切換視窗。

### 5.2 單機手動分別啟動

1. **啟動 Server**（啟動時會自動顯示本機 `Server IP`、Port 與限時秒數）：
   ```bash
   ./server 8888 60        # 文字版
   # 或
   ./gui_server 8888 60    # 支援文字 + 海綿寶寶圖片版
   ```
2. **啟動 Client**：
   ```bash
   ./client 127.0.0.1 8888 王屹閎
   ./new_client 127.0.0.1 8888 蕭立喆
   ./gui_client 127.0.0.1 8888 小美        # 預設文字模式，於大廳輸入 /gui 開啟視窗
   ./gui_client 127.0.0.1 8888 小美 --gui  # 直接以圖片視窗模式啟動
   ```
   > **預設模式調整**：可在 `gui_client.c` 頂端的 `#define DEFAULT_GUI_MODE 0` 改為 `1`（預設直接進圖片視窗）或維持 `0`（預設普通文字模式）。

### 5.3 跨電腦連線

只需其中一台電腦啟動 Server，啟動後終端機橫幅會印出 `Server IP` 與 `Port`。其餘電腦執行 Client 時將 `127.0.0.1` 換成該 Server IP 即可連線（若 Server 開在 Windows 的 WSL2 內，請以系統管理員權限在 PowerShell 設定 `netsh interface portproxy` 轉發埠號並放行防火牆）。

---

## 6. 操作手冊

### 6.1 文字指令版（`client`）

基本對局流程：
1. **加入房間**：輸入 `/join room1`（顯示順位 `Player 1`、`Player 2`、`Player 3`...，滿 3 人可開局）。
2. **開始對局**：輸入 `/start`。
3. **說書人出題**：收到 `🔔 [Dialog Control]` 後，依手牌 `[1]~[6]` 輸入 `/story 2 一句創意描述`。
4. **閒家交混淆牌**：其他玩家各自輸入 `/pick 4`。
5. **投票猜測**：看到說書人描述與打亂後的 `(1)~(N)` 選項後，非說書人各自輸入 `/vote 1`（禁止投給自己）。
6. **回合結算**：全員投完或倒數結束後公布結算報告，等待 **5 秒**（`STATE_ROUND_WAIT`）後自動進入下一回合；先達 **30 分** 者獲勝。

常用指令一覽：

| 指令 | 說明 | 備註 |
| :--- | :--- | :--- |
| `/nick <暱稱>` | 修改個人暱稱 | `STATE_ROUND_WAIT` 期間禁止 |
| `/rooms` | 查詢目前可用房間 | `STATE_ROUND_WAIT` 期間禁止 |
| `/join <房名>` | 建立或加入房間 | 僅限大廳（`STATE_LOBBY`） |
| `/leave` | 離開房間返回大廳 | 任何回合狀態皆可使用 |
| `/start` | 開始遊戲（需 `>= 3` 人） | 僅限 `STATE_WAITING` / `STATE_GAME_OVER` |
| `/story <1-6> <描述>` | 說書人出牌並送出描述 | 僅說書人於出題階段可用 |
| `/pick <1-6>` | 閒家交出混淆牌 | 僅閒家於選牌階段可用 |
| `/vote <1-N>` | 閒家投票猜測正解 | 僅閒家於投票階段可用，禁投自己 |
| `/save` | 手動保存對局進度至 `saves/` | 任何房內狀態皆可使用 |
| `/load [房名]` | 載入存檔恢復進度 | **僅限房主（Player 1）**，`STATE_ROUND_WAIT` 禁止 |
| `/chat <訊息>` | 房內聊天（或直接打字不加 `/`） | 任何階段皆可發言 |
| `/surrender` | 認輸並結束本局 | 遊戲進行中隨時可用（例外動作） |
| `/hand` / `/state` | 查看本地手牌 / 狀態機資訊 | 本地查詢 |
| `/quit` 或 `Ctrl+D` | 正常離線並退出程式 | 另支援 `Ctrl+C` 優雅離線 |

### 6.2 方向鍵互動版（`new_client`）

包含 `client` 的所有指令與功能，並新增鍵盤快捷操作：
- 輪到 `/story`、`/pick`、`/vote` 時，直接按 **`↑` / `↓`** 即可喚出與移動選牌游標（投票時會自動跳過自己出的牌），按 **`Enter`** 確認送出（說書人選完牌後再直接輸入描述按 `Enter`）。
- 按 **`Esc`**（或 `q`）可取消選牌；按 **`/`** 可無縫切換輸入 `/leave`、`/surrender` 等指令。

### 6.3 海綿寶寶圖片版（`gui_client` + `gui_server`）

1. 在文字模式大廳輸入 `/gui`（或啟動時加 `--gui`）開啟視窗。
2. 透過上方工具列按鈕執行：**改暱稱**、**房間列表**、**建立/加入房間**、**開始遊戲**、**離開房間**、**存檔**、**讀檔(房主)**、**認輸**、**切換回指令模式**（僅大廳可切換）。
3. **點選圖片遊玩**：
   - 說書人點擊手牌會跳出含大圖預覽與描述輸入框的對話框。
   - 閒家點擊手牌／上方投票區圖片會跳出確認對話框送出（自己的牌會鎖定不可投）。
   - 非行動時間點擊任一張牌可開啟大圖預覽。
4. **右側分數看板**：即時同步全房玩家分數，**自己的分數會以 `★ 【我】` 置頂標記**；目前說書人標示 `📖`。

---

## 7. 計分規則與防呆機制

### 7.1 計分規則
- **有效投票與棄權**：限時內未投票視為棄權，**棄權者該回合完全不得分**（含基礎分與混淆加分）。
- **有效投票人數 `< 2` 人**：說書人直接得 **`+3` 分**，其餘玩家皆 **`0` 分**（不計算混淆加分）。
- **有效投票人數 `>= 2` 人**：
  - **全猜對或全猜錯**：有投票的閒家各得 **`+2` 分**，說書人 **`0` 分**。
  - **部分猜對**：說書人與猜對的閒家各得 **`+3` 分**。
  - **混淆成功加分**：每個投給非說書人圖片／詞語的投票，使該牌出牌者額外 **`+1` 分**（若該出牌者本回合棄權則不得分）。
- 先達到 **`30` 分** 者獲勝。

### 7.2 系統防呆機制
- **雙端規則驗證**：Client 端預檢狀態、權限與範圍，Server 端對所有指令再驗證一次（防止未授權封包）。
- **5 秒結算等待（`STATE_ROUND_WAIT`）**：每回合公布分數後停留 5 秒供玩家檢視，期間禁止 `/nick`、`/rooms`、`/load`、`/join`、`/start`、`/story`、`/pick`、`/vote`，仍可聊天、`/save`、`/leave`、`/surrender`、`/quit`。
- **房主讀檔與自動備份**：僅 `Player 1` 可執行 `/load`；若已開局且載入其他房間存檔，會先自動保存當前對局。
- **超時與斷線處理**：計時執行緒於剩餘 `<= 10` 秒提醒，超時自動代出或判定棄權；玩家正常／異常斷線自動調整順位與狀態（低於 3 人自動存檔並回到等待狀態）。

---

## 8. 狀態機與通訊協定定義 (`GameState` & `MessageType`)

### 狀態機定義 (`GameState`)

| 代碼 | 狀態名稱 | 說明 |
| :--- | :--- | :--- |
| `0` | `STATE_LOBBY` | S0：大廳等待加入房間 |
| `1` | `STATE_WAITING` | S1：已在房間內，等待人數達標（`>= 3` 人）開始遊戲 |
| `2` | `STATE_STORYTELLER_TURN` | S2：階段 1&2 — 說書人選牌與輸入描述階段 |
| `3` | `STATE_OTHERS_SUBMIT` | S3：階段 3 — 其他玩家選擇混淆詞語牌階段 |
| `4` | `STATE_VOTING` | S4：階段 4 — 所有詞語打亂公布，其他玩家投票猜測階段 |
| `5` | `STATE_GAME_OVER` | S5：階段 5&6 — 達 30 分或認輸後對局結束狀態 |
| `6` | `STATE_ROUND_WAIT` | S6：回合結算顯示分數後 5 秒等待階段 |

### 封包格式 (Line-oriented Text Protocol over TCP)

```text
<MsgTypeCode(int)>|<Param1>|<Param2>|...\n
```

### Client -> Server Request Message Types (`101 ~ 113`)

| 代碼 | 名稱 | 參數數目 | 參數型別與說明 |
| :--- | :--- | :--- | :--- |
| `101` | `MSG_REQ_NICK` | 1 | `(string nickname)` 設定自訂暱稱 |
| `102` | `MSG_REQ_ROOMS` | 0 | 無參數，查詢目前並行房間列表 |
| `103` | `MSG_REQ_JOIN` | 1 | `(string room_id)` 加入或建立指定房間（GUI 模式房間以 `GUI_` 前綴區隔） |
| `104` | `MSG_REQ_LEAVE` | 0 | 無參數，離開目前房間返回大廳（例外動作：任何回合狀態皆允許） |
| `105` | `MSG_REQ_START` | 0 | 無參數，請求開始遊戲（需 `>= 3` 人） |
| `106` | `MSG_REQ_STORY` | 2 | `(int card_idx 1..6, string clue)` 說書人出牌與描述 |
| `107` | `MSG_REQ_PICK` | 1 | `(int card_idx 1..6)` 閒家交出混淆詞語牌 |
| `108` | `MSG_REQ_VOTE` | 1 | `(int pool_idx 1..N)` 閒家對打亂後的詞語投票 |
| `109` | `MSG_REQ_SAVE` | 0 | 無參數，儲存目前未完成的對局進度 |
| `110` | `MSG_REQ_LOAD` | 1 | `(string room_id)` 載入先前保存的對局進度（僅限房主） |
| `111` | `MSG_REQ_CHAT` | 1 | `(string text)` 房間內即時聊天互動 |
| `112` | `MSG_REQ_SURRENDER` | 0 | 無參數，認輸並結束本局（例外動作：未輪到行動時亦允許送出） |
| `113` | `MSG_REQ_QUIT` | 0 | 無參數，正常退出連線（含按下 `Ctrl+D` 觸發） |

### Server -> Client Response / Dialog Control Message Types (`201 ~ 212`)

| 代碼 | 名稱 | 參數數目 | 參數型別與說明 |
| :--- | :--- | :--- | :--- |
| `201` | `MSG_RES_WELCOME` | 2 | `(int player_order, string default_nick)` 告知第幾位連上 Server |
| `202` | `MSG_RES_ROOM_JOIN` | 4 | `(string room_id, int order_in_room, int total_in_room, string role_desc)` 告知玩家房內順位與角色 |
| `203` | `MSG_RES_STATE` | 5 | `(int state, int round, int is_storyteller, string st_nick, int timeout_sec)` 同步 Client 狀態機與說書人資訊 |
| `204` | `MSG_RES_HAND` | 2+N | `(int score, int count, string w1, ..., string wN)` 同步玩家手牌與分數 |
| `205` | `MSG_RES_DIALOG` | 3 | `(int expected_req_code, int max_choice, string prompt)` 【Dialog Control】通知輪到該 Client 行動 |
| `206` | `MSG_RES_CLUE` | 2 | `(string st_nick, string clue)` 公布說書人描述 |
| `207` | `MSG_RES_POOL` | 2+N | `(int count, int self_pool_idx, string w1, ..., string wN)` 公布打亂後詞語池並標記自己出的牌索引 |
| `208` | `MSG_RES_RESULT` | 1 | `(string formatted_report)` 公布回合結算與計分詳情 |
| `209` | `MSG_RES_TIMER` | 1 | `(int remaining_sec)` 回合倒數計時提醒 |
| `210` | `MSG_RES_INFO` | 1 | `(string info_msg)` 系統狀態、斷線排除、存讀檔、分數看板與房間廣播通知 |
| `211` | `MSG_RES_ERROR` | 2 | `(int err_code, string err_msg)` 協定或規則拒絕回應 |
| `212` | `MSG_RES_GAMEOVER` | 2 | `(string winner_nick, int final_score)` 公布達 30 分獲勝或認輸結果 |

---

## 9. 常見問題排解

- **`無法載入 words.txt`**：請確認終端機目前所在目錄（`pwd`）與 `words.txt` 在同一層。
- **`海綿寶寶圖片牌庫數量不足`**：請確認 `asset/spongebob_frames/` 內已有下載或解壓後的 `.jpg` 圖片（至少 18 張）。
- **`無法初始化 GTK 視窗`**：請確認環境支援圖形輸出（WSL2 需啟用 WSLg 或設定 `DISPLAY=:0`）。
- **`bind: Address already in use`**：代表前一個 Server 仍佔用該 Port，請執行 `pkill -f "./server"` / `pkill -f "./gui_server"` 或改用其他 Port。
