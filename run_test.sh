#!/usr/bin/env bash
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

MODE="${1:-}"
PORT="${2:-8888}"
TIMEOUT="${3:-60}"

if [[ -z "$MODE" ]]; then
    echo "=========================================="
    echo "  妙語說書人 Dixit - 1 Server + 3 Clients 啟動器"
    echo "=========================================="
    echo "  1) 文字版 (server + client)"
    echo "  2) 方向鍵文字版 (server + new_client)"
    echo "  3) GUI 圖片版 (gui_server + gui_client --gui)"
    read -rp "請選擇模式 [1-3] (預設 1): " CHOICE
    case "$CHOICE" in
        2) MODE="new" ;;
        3) MODE="gui" ;;
        *) MODE="cli" ;;
    esac
fi

case "$MODE" in
    cli|1)
        SRV_BIN="./server"
        CLI_BIN="./client"
        CLI_EXTRA=""
        ;;
    new|2)
        SRV_BIN="./server"
        CLI_BIN="./new_client"
        CLI_EXTRA=""
        ;;
    gui|3)
        SRV_BIN="./gui_server"
        CLI_BIN="./gui_client"
        CLI_EXTRA="--gui"
        ;;
    *)
        echo "用法: $0 [cli|new|gui] [port] [timeout]"
        exit 1
        ;;
esac

if [[ ! -x "$SRV_BIN" || ! -x "$CLI_BIN" ]]; then
    echo "[Build] 偵測到執行檔尚未編譯，自動執行 make..."
    make
fi

if command -v tmux >/dev/null 2>&1; then
    SESSION="dixit_test"
    tmux kill-session -t "$SESSION" 2>/dev/null || true

    if [[ "$MODE" == "gui" || "$MODE" == "3" ]]; then
        ENV_PREFIX="DISPLAY=${DISPLAY:-:0} "
    else
        ENV_PREFIX=""
    fi

    tmux new-session -d -s "$SESSION" -c "$SCRIPT_DIR" "$SRV_BIN $PORT $TIMEOUT"
    if [[ "$MODE" == "gui" || "$MODE" == "3" ]]; then
        tmux set-environment -t "$SESSION" DISPLAY "${DISPLAY:-:0}"
    fi
    tmux set-option -t "$SESSION" mouse on

    tmux split-window -h -t "$SESSION:0.0" -c "$SCRIPT_DIR" "sleep 0.6 && ${ENV_PREFIX}$CLI_BIN 127.0.0.1 $PORT Player1 $CLI_EXTRA"
    tmux split-window -v -t "$SESSION:0.0" -c "$SCRIPT_DIR" "sleep 0.9 && ${ENV_PREFIX}$CLI_BIN 127.0.0.1 $PORT Player2 $CLI_EXTRA"
    tmux split-window -v -t "$SESSION:0.1" -c "$SCRIPT_DIR" "sleep 1.2 && ${ENV_PREFIX}$CLI_BIN 127.0.0.1 $PORT Player3 $CLI_EXTRA"
    tmux select-layout -t "$SESSION:0" tiled
    tmux select-pane -t "$SESSION:0.1"

    echo "[Info] 已啟動 tmux 2x2 四窗格 (可滑鼠點擊切換視窗，按 Ctrl+B 再按 d 離開 / kill-session 關閉)"
    exec tmux attach-session -t "$SESSION"
else
    if [[ "$MODE" == "gui" || "$MODE" == "3" ]]; then
        echo "[Info] 未偵測到 tmux，改為背景啟動 3 個 GUI Client + 前景 Server (按 Ctrl+C 結束全部)"
        PIDS=()
        cleanup() {
            for pid in "${PIDS[@]}"; do
                kill "$pid" 2>/dev/null || true
            done
        }
        trap cleanup EXIT INT TERM

        $SRV_BIN "$PORT" "$TIMEOUT" &
        SRV_PID=$!
        PIDS+=("$SRV_PID")
        sleep 0.6
        "$CLI_BIN" 127.0.0.1 "$PORT" Player1 $CLI_EXTRA &
        PIDS+=("$!")
        sleep 0.3
        "$CLI_BIN" 127.0.0.1 "$PORT" Player2 $CLI_EXTRA &
        PIDS+=("$!")
        sleep 0.3
        "$CLI_BIN" 127.0.0.1 "$PORT" Player3 $CLI_EXTRA &
        PIDS+=("$!")
        wait "$SRV_PID"
    else
        echo "[Error] 文字互動模式需要 tmux，請先執行 sudo apt-get install -y tmux，或手動開 4 個終端機分別執行。"
        exit 1
    fi
fi
