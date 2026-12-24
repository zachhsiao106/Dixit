import subprocess
import time
import os

PORT = 9125
TIMEOUT_SEC = 3

class CClientProc:
    def __init__(self, label, nick):
        self.label = label
        self.nick = nick
        self.proc = subprocess.Popen(
            ["./client", "127.0.0.1", str(PORT), nick],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT
        )
        os.set_blocking(self.proc.stdout.fileno(), False)

    def cmd(self, text):
        print(f"👉 [{self.label} ({self.nick}) 輸入] {text}")
        if self.proc.stdin:
            self.proc.stdin.write((text + "\n").encode("utf-8"))
            self.proc.stdin.flush()

    def send_ctrl_d(self):
        print(f"⌨️ [{self.label} ({self.nick}) 按下 Ctrl+D (EOF)]")
        if self.proc.stdin:
            self.proc.stdin.close()
            self.proc.stdin = None

    def read_out(self):
        chunks = []
        fd = self.proc.stdout.fileno()
        while True:
            try:
                data = os.read(fd, 4096)
                if not data:
                    break
                chunks.append(data)
            except BlockingIOError:
                break
        return b"".join(chunks).decode("utf-8", errors="ignore")

    def kill_abnormally(self):
        print(f"⚡ [{self.label} ({self.nick}) 模擬異常斷線 SIGKILL]")
        self.proc.kill()
        self.proc.wait()

def wait_and_collect(clients, sec=0.4):
    time.sleep(sec)
    res = {}
    for c in clients:
        s = c.read_out()
        if s:
            res[c.label] = s
    return res

def main():
    print("==========================================================================")
    print("  啟動純 C 語言《妙語說書人》Stateful Server & Stateful Client 實機驗證")
    print("==========================================================================")
    srv = subprocess.Popen(
        ["./server", str(PORT), str(TIMEOUT_SEC)],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT
    )
    time.sleep(0.5)

    try:
        c1 = CClientProc("Client1", "王屹閎")
        c2 = CClientProc("Client2", "蕭立喆")
        c3 = CClientProc("Client3", "小美")
        c4 = CClientProc("Client4", "阿明")
        c5 = CClientProc("Client5", "路人甲")
        all_c = [c1, c2, c3, c4, c5]
        out = wait_and_collect(all_c, 0.5)
        print(out.get("Client1", ""))

        print("\n--- [測試 1：玩家依序加入房間，Server 明確回應 Player 1 / Player 2 / Player 3 順位與多房間並行] ---")
        c1.cmd("/join 決戰房A")
        out = wait_and_collect(all_c, 0.25)
        print(out.get("Client1", ""))

        c2.cmd("/join 決戰房A")
        out = wait_and_collect(all_c, 0.25)
        print(out.get("Client2", ""))

        c3.cmd("/join 決戰房A")
        out = wait_and_collect(all_c, 0.25)
        print(out.get("Client3", ""))

        c4.cmd("/join 決戰房A")
        c5.cmd("/join 休閒房B")
        wait_and_collect(all_c, 0.25)

        c1.cmd("/rooms")
        out = wait_and_collect(all_c, 0.25)
        print(out.get("Client1", ""))

        print("\n--- [測試 2：開始對局、Dialog Control 對話控制、Stateful Client 本地規則攔截] ---")
        c1.cmd("/start")
        out = wait_and_collect(all_c, 0.4)
        print(out.get("Client1", ""))

        # 測試 Stateful Client 本地攔截：非說書人 (蕭立喆) 嘗試在未收到 Dialog Control 授權時執行 /story
        c2.cmd("/story 1 我也想當說書人")
        out = wait_and_collect(all_c, 0.25)
        print(out.get("Client2", "").strip())

        # 測試 Stateful Client 本地攔截：說書人 (王屹閎) 嘗試打出不存在的第 9 張牌
        c1.cmd("/story 9 超出手牌範圍測試")
        out = wait_and_collect(all_c, 0.25)
        print(out.get("Client1", "").strip())

        # 說書人 (王屹閎) 正常出第 1 張牌並給描述
        c1.cmd("/story 1 夜晚天空中最閃耀的奇觀")
        out = wait_and_collect(all_c, 0.4)
        print(out.get("Client2", ""))

        # 其他三位玩家交出混淆詞語牌
        c2.cmd("/pick 1")
        c3.cmd("/pick 2")
        c4.cmd("/pick 3")
        out = wait_and_collect(all_c, 0.4)
        c2_pool_text = out.get("Client2", "")
        print(c2_pool_text)

        # 測試 Stateful Client 本地攔截：玩家故意投給自己出的混淆詞語牌
        for line in c2_pool_text.splitlines():
            if "您自己出的牌" in line:
                for idx in [1, 2, 3, 4]:
                    if f"({idx})" in line:
                        c2.cmd(f"/vote {idx}")
                        err_out = wait_and_collect(all_c, 0.2)
                        print(err_out.get("Client2", "").strip())
                        break

        # 正常完成投票
        for cli in [c2, c3, c4]:
            for v in [1, 2, 3, 4]:
                cli.cmd(f"/vote {v}")
                r = wait_and_collect(all_c, 0.15)
                msg_c = r.get(cli.label, "")
                if "您已成功投給" in msg_c or "回合結算報告" in r.get("Client1", ""):
                    if "回合結算報告" in r.get("Client1", ""):
                        print(r.get("Client1", ""))
                    break

        print("\n--- [測試 3：Multi-threaded Timer 回合倒數與超時防呆機制 (自動代出與自動棄權)] ---")
        print(f"等待 {TIMEOUT_SEC + 1} 秒讓第 2 回合說書人超時未出題...")
        out = wait_and_collect(all_c, TIMEOUT_SEC + 1.2)
        print(out.get("Client1", ""))

        print(f"等待 {TIMEOUT_SEC + 1} 秒讓其他玩家超時未交混淆詞...")
        out = wait_and_collect(all_c, TIMEOUT_SEC + 1.2)
        print(out.get("Client1", ""))

        print(f"等待 {TIMEOUT_SEC + 1} 秒讓其他玩家超時未投票...")
        out = wait_and_collect(all_c, TIMEOUT_SEC + 1.2)
        print(out.get("Client1", ""))

        print("\n--- [測試 4：動態斷線偵測 (Client4 異常斷線) 與 Ctrl+D 特殊按鍵處理 (Client5)] ---")
        c4.kill_abnormally()
        all_c.remove(c4)
        out = wait_and_collect(all_c, 0.5)
        print(out.get("Client1", ""))

        c5.send_ctrl_d()
        out = wait_and_collect(all_c, 0.4)
        print(out.get("Client5", ""))
        all_c.remove(c5)

        print("\n--- [測試 5：對局狀態保存 (/save) 與讀取恢復 (/load) 並衝刺 30 分獲勝] ---")
        c1.cmd("/save")
        out = wait_and_collect(all_c, 0.3)
        print(out.get("Client1", ""))

        # 將存檔中 王屹閎 的分數設為 28 分，測試 /load 恢復後達 30 分獲勝
        with open("saves/room_決戰房A.sav", "r", encoding="utf-8") as f:
            lines = f.read().splitlines()
        new_lines = []
        for ln in lines:
            if ln.startswith("王屹閎\t"):
                parts = ln.split("\t")
                parts[1] = "28"
                new_lines.append("\t".join(parts))
            else:
                new_lines.append(ln)
        with open("saves/room_決戰房A.sav", "w", encoding="utf-8") as f:
            f.write("\n".join(new_lines) + "\n")

        c1.cmd("/load 決戰房A")
        out = wait_and_collect(all_c, 0.4)
        print(out.get("Client1", ""))

        # 第 3 回合說書人是 小美 (c3)
        c3.cmd("/story 1 交大校園最美的風景")
        wait_and_collect(all_c, 0.3)
        c1.cmd("/pick 1")
        c2.cmd("/pick 1")
        wait_and_collect(all_c, 0.3)

        for cli in [c1, c2]:
            for v in [1, 2, 3]:
                cli.cmd(f"/vote {v}")
                r = wait_and_collect(all_c, 0.2)
                if "回合結算報告" in r.get("Client1", ""):
                    print(r.get("Client1", ""))
                if "您已成功投給" in r.get(cli.label, "") or "對局結束" in r.get("Client1", ""):
                    break

        for c in all_c:
            c.send_ctrl_d()
        wait_and_collect(all_c, 0.3)

    finally:
        srv.terminate()
        srv.wait()

if __name__ == "__main__":
    main()