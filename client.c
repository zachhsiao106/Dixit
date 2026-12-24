#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#include "protocol.h"

//Stateful Client
typedef struct {
    int sock_fd;
    GameState state;
    int global_order;
    int player_number;
    char nickname[MAX_NICK_LEN];
    char room_id[MAX_ROOM_LEN];
    int round_num;
    bool is_storyteller;
    char storyteller_nick[MAX_NICK_LEN];
    char current_clue[MAX_CLUE_LEN];
    int score;

    char hand[HAND_SIZE][MAX_WORD_LEN];
    int hand_count;

    char pool[MAX_PLAYERS_IN_ROOM][MAX_WORD_LEN];
    int pool_count;
    int self_pool_idx;

    bool dialog_authorized;
    MessageType expected_req_type;
    int max_valid_choice;
} LocalClientState;

static LocalClientState g_cli;
static volatile sig_atomic_t g_client_running = 1;

static void handle_sigint(int sig) {
    (void)sig;
    g_client_running = 0;
}

static void safe_copy(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_sz) len = dst_sz - 1;
    memmove(dst, src, len);
    dst[len] = '\0';
}

static void trim_str(char *s) {
    int len = (int)strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static void restore_newlines(char *s) {
    for (int i = 0; s[i] != '\0'; ++i) {
        if (s[i] == '\x1F') s[i] = '\n';
    }
}

static void send_request(MessageType req_type, const char *payload) {
    if (g_cli.sock_fd < 0) return;
    char buf[MAX_LINE_LEN];
    int n;
    if (payload && strlen(payload) > 0) {
        n = snprintf(buf, sizeof(buf), "%d|%s\n", (int)req_type, payload);
    } else {
        n = snprintf(buf, sizeof(buf), "%d|\n", (int)req_type);
    }
    if (n > 0) {
        send(g_cli.sock_fd, buf, (size_t)n, MSG_NOSIGNAL);
    }
}

static void display_local_hand(void) {
    printf(ANSI_CYAN "========================================================\n" ANSI_RESET);
    printf(ANSI_BOLD " [Stateful Client 本地牌組] 玩家【%s】 (目前得分: %d / %d 分)\n" ANSI_RESET,
           g_cli.nickname, g_cli.score, WINNING_SCORE);
    if (g_cli.hand_count == 0) {
        printf("  (目前尚無手牌，等待莊家發牌)\n");
    } else {
        for (int i = 0; i < g_cli.hand_count; ++i) {
            printf("  " ANSI_YELLOW "[%d]" ANSI_RESET " %s\n", i + 1, g_cli.hand[i]);
        }
    }
    printf(ANSI_CYAN "========================================================\n" ANSI_RESET);
    fflush(stdout);
}

static void display_help(void) {
    printf(ANSI_GREEN
           "\n================ 《妙語說書人 Dixit》Client 指令選單 ================\n"
           "  /nick <暱稱>                 : 設定或修改個人自訂暱稱 (MSG_REQ_NICK=101)\n"
           "  /rooms                       : 查詢目前 Server 所有並行房間 (MSG_REQ_ROOMS=102)\n"
           "  /join <房間名稱>             : 建立或加入指定遊戲房間 (MSG_REQ_JOIN=103)\n"
           "  /leave                       : [例外指令] 隨時離開房間返回大廳 (MSG_REQ_LEAVE=104)\n"
           "  /start                       : 在房間內開始對局，需 >=3 人 (MSG_REQ_START=105)\n"
           "  /story <手牌1-6> <一句描述>  : [說書人專用] 選牌並傳送描述 (MSG_REQ_STORY=106)\n"
           "  /pick <手牌1-6>              : [閒家專用] 選出混淆的詞語牌 (MSG_REQ_PICK=107)\n"
           "  /vote <編號1-N>              : [閒家專用] 投票猜測說書人的詞 (MSG_REQ_VOTE=108)\n"
           "  /save                        : 儲存未完成的對局進度 (MSG_REQ_SAVE=109)\n"
           "  /load [房間名稱]             : 讀取並恢復先前保存的對局，僅限房間主持人使用 (MSG_REQ_LOAD=110)\n"
           "  /chat <訊息>                 : 在房間內發送即時聊天訊息 (MSG_REQ_CHAT=111)\n"
           "  /surrender                   : [例外指令] 未輪到行動時亦可隨時認輸 (MSG_REQ_SURRENDER=112)\n"
           "  /hand                        : [本地查詢] 直接顯示 Client 本地儲存之手牌與狀態\n"
           "  /state                       : [本地查詢] 檢視 Stateful Client 內部狀態機資訊\n"
           "  /quit (或按 Ctrl+D)          : 正常結束連線並退出程式 (MSG_REQ_QUIT=113)\n"
           "=====================================================================\n"
           ANSI_RESET);
    fflush(stdout);
}

// 處理來自 Server 的協定回應並更新 Stateful Client 本地狀態機
static void handle_server_response(char *line) {
    trim_str(line);
    if (strlen(line) == 0) return;

    char *bar = strchr(line, '|');
    if (!bar) return;
    *bar = '\0';
    int code = atoi(line);
    char *payload = bar + 1;
    restore_newlines(payload);

    switch ((MessageType)code) {
        case MSG_RES_WELCOME: {
            char *sep = strchr(payload, '|');
            if (sep) {
                *sep = '\0';
                g_cli.global_order = atoi(payload);
                if (strlen(g_cli.nickname) == 0) {
                    safe_copy(g_cli.nickname, MAX_NICK_LEN, sep + 1);
                }
            }
            printf(ANSI_GREEN "\n************************************************************\n"
                   "  歡迎連上《妙語說書人 Dixit》伺服器！\n"
                   "  您是第 %d 位連上 Server 的使用者，目前暱稱為：【%s】\n"
                   "  輸入 /help 查看指令，或輸入 /join <房間名> 加入對局！\n"
                   "************************************************************\n" ANSI_RESET,
                   g_cli.global_order, g_cli.nickname);
            break;
        }

        case MSG_RES_ROOM_JOIN: {
            char *saveptr = NULL;
            char *r_id = strtok_r(payload, "|", &saveptr);
            char *ord_s = strtok_r(NULL, "|", &saveptr);
            char *tot_s = strtok_r(NULL, "|", &saveptr);
            char *desc = strtok_r(NULL, "", &saveptr);
            if (r_id && ord_s && tot_s && desc) {
                safe_copy(g_cli.room_id, MAX_ROOM_LEN, r_id);
                g_cli.player_number = atoi(ord_s);
                printf(ANSI_YELLOW "\n[加入房間成功] 您已進入房間【%s】(目前人數: %s 人)\n"
                       "  >>> 您的角色身分：%s <<<\n" ANSI_RESET,
                       g_cli.room_id, tot_s, desc);
            }
            break;
        }

        case MSG_RES_STATE: {
            char *saveptr = NULL;
            char *st_s = strtok_r(payload, "|", &saveptr);
            char *rd_s = strtok_r(NULL, "|", &saveptr);
            char *isst_s = strtok_r(NULL, "|", &saveptr);
            char *st_nick = strtok_r(NULL, "|", &saveptr);
            if (st_s && rd_s && isst_s && st_nick) {
                g_cli.state = (GameState)atoi(st_s);
                g_cli.round_num = atoi(rd_s);
                g_cli.is_storyteller = (atoi(isst_s) == 1);
                safe_copy(g_cli.storyteller_nick, MAX_NICK_LEN, st_nick);
                g_cli.dialog_authorized = false;
                g_cli.expected_req_type = 0;
                if (g_cli.state == STATE_LOBBY || g_cli.state == STATE_WAITING ||
                    g_cli.state == STATE_STORYTELLER_TURN || g_cli.state == STATE_GAME_OVER) {
                    g_cli.current_clue[0] = '\0';
                }
            }
            break;
        }

        case MSG_RES_HAND: {
            char *saveptr = NULL;
            char *sc_s = strtok_r(payload, "|", &saveptr);
            char *cnt_s = strtok_r(NULL, "|", &saveptr);
            if (sc_s && cnt_s) {
                g_cli.score = atoi(sc_s);
                int cnt = atoi(cnt_s);
                if (cnt > HAND_SIZE) cnt = HAND_SIZE;
                g_cli.hand_count = 0;
                for (int i = 0; i < cnt; ++i) {
                    char *w = strtok_r(NULL, "|", &saveptr);
                    if (w) {
                        safe_copy(g_cli.hand[g_cli.hand_count++], MAX_WORD_LEN, w);
                    }
                }
                display_local_hand();
            }
            break;
        }

        case MSG_RES_DIALOG: {
            char *saveptr = NULL;
            char *req_s = strtok_r(payload, "|", &saveptr);
            char *max_s = strtok_r(NULL, "|", &saveptr);
            char *prompt = strtok_r(NULL, "", &saveptr);
            if (req_s && max_s && prompt) {
                g_cli.dialog_authorized = true;
                g_cli.expected_req_type = (MessageType)atoi(req_s);
                g_cli.max_valid_choice = atoi(max_s);
                printf(ANSI_MAGENTA "\n🔔 [Dialog Control 行動通知] %s\n" ANSI_RESET, prompt);
            }
            break;
        }

        case MSG_RES_CLUE: {
            char *sep = strchr(payload, '|');
            if (sep) {
                *sep = '\0';
                safe_copy(g_cli.storyteller_nick, MAX_NICK_LEN, payload);
                safe_copy(g_cli.current_clue, MAX_CLUE_LEN, sep + 1);
                printf(ANSI_YELLOW "\n--------------------------------------------------------\n"
                       "📢 [公布說書人描述] 說書人【%s】給出的描述是：\n"
                       "   >>> 「 %s 」 <<<\n"
                       "--------------------------------------------------------\n" ANSI_RESET,
                       payload, sep + 1);
            }
            break;
        }

        case MSG_RES_POOL: {
            char *saveptr = NULL;
            char *cnt_s = strtok_r(payload, "|", &saveptr);
            char *self_s = strtok_r(NULL, "|", &saveptr);
            if (cnt_s && self_s) {
                int cnt = atoi(cnt_s);
                g_cli.self_pool_idx = atoi(self_s);
                g_cli.pool_count = 0;
                printf(ANSI_CYAN "\n========================================================\n"
                       "🎲 [公布打亂順序後的詞語牌] 請準備猜測哪張是說書人的牌：\n" ANSI_RESET);
                if (strlen(g_cli.current_clue) > 0) {
                    printf(ANSI_YELLOW "📢 說書人【%s】的描述：「%s」\n" ANSI_RESET,
                           g_cli.storyteller_nick, g_cli.current_clue);
                }
                for (int i = 0; i < cnt && i < MAX_PLAYERS_IN_ROOM; ++i) {
                    char *w = strtok_r(NULL, "|", &saveptr);
                    if (w) {
                        safe_copy(g_cli.pool[g_cli.pool_count++], MAX_WORD_LEN, w);
                        if (i + 1 == g_cli.self_pool_idx) {
                            printf("  (%d) %s " ANSI_RED "(← 您自己出的牌，不可投給此項)" ANSI_RESET "\n", i + 1, w);
                        } else {
                            printf("  (%d) %s\n", i + 1, w);
                        }
                    }
                }
                printf(ANSI_CYAN "========================================================\n" ANSI_RESET);
            }
            break;
        }

        case MSG_RES_RESULT: {
            printf(ANSI_GREEN "%s\n" ANSI_RESET, payload);
            break;
        }

        case MSG_RES_TIMER: {
            printf(ANSI_RED "⏰ [回合倒數提醒] 本階段剩餘 %s 秒，請尚未行動的玩家儘速操作！\n" ANSI_RESET, payload);
            break;
        }

        case MSG_RES_INFO: {
            printf("%s\n", payload);
            break;
        }

        case MSG_RES_ERROR: {
            char *sep = strchr(payload, '|');
            if (sep) {
                *sep = '\0';
                printf(ANSI_RED "❌ [錯誤/規則拒絕 (Code %s)] %s\n" ANSI_RESET, payload, sep + 1);
            } else {
                printf(ANSI_RED "❌ [錯誤] %s\n" ANSI_RESET, payload);
            }
            break;
        }

        case MSG_RES_GAMEOVER: {
            char *sep = strchr(payload, '|');
            if (sep) {
                *sep = '\0';
                printf(ANSI_YELLOW "\n🎉🎉🎉====================================================🎉🎉🎉\n"
                       "  【對局結束】恭喜玩家【%s】以 %s 分贏得本場《妙語說書人》勝利！\n"
                       "  您可輸入 /start 重新開始新一局，或輸入 /leave 返回大廳。\n"
                       "🎉🎉🎉====================================================🎉🎉🎉\n" ANSI_RESET,
                       payload, sep + 1);
            }
            break;
        }

        default:
            printf("[Server] %s\n", payload);
            break;
    }
    fflush(stdout);
}

// Stateful Client 讀取使用者輸入並執行「本地規則與狀態檢查」後才送往 Server
static void handle_user_input(char *line) {
    trim_str(line);
    if (strlen(line) == 0) return;

    if (strcmp(line, "/help") == 0) {
        display_help();
        return;
    }
    if (strcmp(line, "/hand") == 0) {
        display_local_hand();
        return;
    }
    if (strcmp(line, "/state") == 0) {
        printf(ANSI_CYAN "[Stateful Client 本地狀態檢查] 目前狀態: %s | 房間: %s | 順位: Player %d | "
               "說書人: %s | Dialog Control 授權: %s\n" ANSI_RESET,
               state_to_str(g_cli.state),
               (strlen(g_cli.room_id) > 0 ? g_cli.room_id : "無(大廳)"),
               g_cli.player_number,
               g_cli.storyteller_nick,
               g_cli.dialog_authorized ? "已授權行動" : "等待中(未授權)");
        fflush(stdout);
        return;
    }
    if (strcmp(line, "/quit") == 0) {
        send_request(MSG_REQ_QUIT, "");
        g_client_running = 0;
        return;
    }

    char cmd[64] = {0};
    char rest[MAX_LINE_LEN] = {0};
    char *space = strchr(line, ' ');
    if (space) {
        size_t c_len = (size_t)(space - line);
        if (c_len >= sizeof(cmd)) c_len = sizeof(cmd) - 1;
        memcpy(cmd, line, c_len);
        cmd[c_len] = '\0';
        while (*space == ' ') space++;
        safe_copy(rest, sizeof(rest), space);
    } else {
        safe_copy(cmd, sizeof(cmd), line);
    }

    if (strcmp(cmd, "/nick") == 0) {
        if (g_cli.state == STATE_ROUND_WAIT) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 回合結算等待階段（5 秒），暫時禁止更改暱稱！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        if (strlen(rest) == 0) {
            printf(ANSI_RED "[Client 本地防呆] 請輸入有效的暱稱，用法：/nick <暱稱>\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        safe_copy(g_cli.nickname, MAX_NICK_LEN, rest);
        send_request(MSG_REQ_NICK, rest);
        return;
    }

    if (strcmp(cmd, "/rooms") == 0) {
        if (g_cli.state == STATE_ROUND_WAIT) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 回合結算等待階段（5 秒），暫時禁止查詢房間列表！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        send_request(MSG_REQ_ROOMS, "");
        return;
    }

    if (strcmp(cmd, "/join") == 0) {
        if (g_cli.state != STATE_LOBBY) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 您目前已在房間【%s】中 (%s)，請先輸入 /leave 離開房間！\n" ANSI_RESET,
                   g_cli.room_id, state_to_str(g_cli.state));
            fflush(stdout);
            return;
        }
        if (strlen(rest) == 0) {
            printf(ANSI_RED "[Client 本地防呆] 請指定房間名稱，用法：/join <房間名稱>\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        send_request(MSG_REQ_JOIN, rest);
        return;
    }

    if (strcmp(cmd, "/leave") == 0) {
        if (g_cli.state == STATE_LOBBY) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 您目前在大廳中，尚未加入任何房間。\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        send_request(MSG_REQ_LEAVE, "");
        g_cli.room_id[0] = '\0';
        g_cli.hand_count = 0;
        return;
    }

    if (strcmp(cmd, "/surrender") == 0) {
        if (g_cli.state != STATE_STORYTELLER_TURN &&
            g_cli.state != STATE_OTHERS_SUBMIT &&
            g_cli.state != STATE_VOTING &&
            g_cli.state != STATE_ROUND_WAIT) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 目前不在遊戲對局進行中，無法認輸。\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        send_request(MSG_REQ_SURRENDER, "");
        return;
    }

    if (strcmp(cmd, "/start") == 0) {
        if (g_cli.state != STATE_WAITING && g_cli.state != STATE_GAME_OVER) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 目前狀態為 %s，無法重複啟動對局！\n" ANSI_RESET,
                   state_to_str(g_cli.state));
            fflush(stdout);
            return;
        }
        send_request(MSG_REQ_START, "");
        return;
    }

    if (strcmp(cmd, "/story") == 0) {
        if (g_cli.state != STATE_STORYTELLER_TURN || !g_cli.is_storyteller ||
            !g_cli.dialog_authorized || g_cli.expected_req_type != MSG_REQ_STORY) {
            printf(ANSI_RED "[Stateful Client 本地攔截] 目前未輪到您擔任說書人出題（或 Server 尚未透過 Dialog Control 授權您行動）！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        int idx = 0;
        char clue[MAX_CLUE_LEN] = {0};
        char *sp = strchr(rest, ' ');
        if (sp) {
            *sp = '\0';
            idx = atoi(rest);
            while (*(++sp) == ' ') {}
            safe_copy(clue, sizeof(clue), sp);
        }
        if (idx < 1 || idx > g_cli.hand_count) {
            printf(ANSI_RED "[Stateful Client 本地規則檢查] 無效的手牌編號！您只有 1 ~ %d 號手牌，不可打出不存在的牌。\n" ANSI_RESET,
                   g_cli.hand_count);
            fflush(stdout);
            return;
        }
        if (strlen(clue) == 0) {
            printf(ANSI_RED "[Stateful Client 本地規則檢查] 說書人描述不可為空白！用法：/story <編號1-6> <一句描述>\n" ANSI_RESET);
            fflush(stdout);
            return;
        }

        char payload[MAX_LINE_LEN];
        snprintf(payload, sizeof(payload), "%d|%s", idx, clue);
        g_cli.dialog_authorized = false;
        send_request(MSG_REQ_STORY, payload);
        return;
    }

    if (strcmp(cmd, "/pick") == 0) {
        if (g_cli.state != STATE_OTHERS_SUBMIT || g_cli.is_storyteller ||
            !g_cli.dialog_authorized || g_cli.expected_req_type != MSG_REQ_PICK) {
            printf(ANSI_RED "[Stateful Client 本地攔截] 目前不是您選擇混淆詞語的回合（說書人不可選混淆詞，或您已出過牌）！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        int idx = atoi(rest);
        if (idx < 1 || idx > g_cli.hand_count) {
            printf(ANSI_RED "[Stateful Client 本地規則檢查] 無效的手牌編號！您本地手牌僅有 1 ~ %d 號，不可打出沒有的牌。\n" ANSI_RESET,
                   g_cli.hand_count);
            fflush(stdout);
            return;
        }
        char payload[32];
        snprintf(payload, sizeof(payload), "%d", idx);
        g_cli.dialog_authorized = false;
        send_request(MSG_REQ_PICK, payload);
        return;
    }

    if (strcmp(cmd, "/vote") == 0) {
        if (g_cli.state != STATE_VOTING || g_cli.is_storyteller ||
            !g_cli.dialog_authorized || g_cli.expected_req_type != MSG_REQ_VOTE) {
            printf(ANSI_RED "[Stateful Client 本地攔截] 目前未輪到您投票（說書人不可投票，或尚未進入投票階段）！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        int v_idx = atoi(rest);
        if (v_idx < 1 || v_idx > g_cli.pool_count) {
            printf(ANSI_RED "[Stateful Client 本地規則檢查] 無效的投票編號！請輸入 1 ~ %d 之間的數字。\n" ANSI_RESET,
                   g_cli.pool_count);
            fflush(stdout);
            return;
        }
        if (v_idx == g_cli.self_pool_idx) {
            printf(ANSI_RED "[Stateful Client 本地規則檢查] 違反遊戲規則！編號 (%d)「%s」是您自己交出的混淆詞語牌，不可投給自己！\n" ANSI_RESET,
                   v_idx, g_cli.pool[v_idx - 1]);
            fflush(stdout);
            return;
        }
        char payload[32];
        snprintf(payload, sizeof(payload), "%d", v_idx);
        g_cli.dialog_authorized = false;
        send_request(MSG_REQ_VOTE, payload);
        return;
    }

    if (strcmp(cmd, "/save") == 0) {
        send_request(MSG_REQ_SAVE, "");
        return;
    }
    if (strcmp(cmd, "/load") == 0) {
        if (g_cli.state == STATE_LOBBY) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 請先加入房間才能載入對局進度！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        if (g_cli.state == STATE_ROUND_WAIT) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] 回合結算等待階段（5 秒），暫時禁止載入對局進度！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        if (g_cli.player_number != 1) {
            printf(ANSI_RED "[Client 本地權限檢查攔截] 只有房主 (Player 1) 才能載入對局進度！\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        send_request(MSG_REQ_LOAD, rest);
        return;
    }
    if (strcmp(cmd, "/chat") == 0) {
        if (strlen(rest) > 0) send_request(MSG_REQ_CHAT, rest);
        return;
    }

    if (line[0] != '/') {
        send_request(MSG_REQ_CHAT, line);
        return;
    }

    printf(ANSI_RED "[Client 本地提示] 未知的指令「%s」，請輸入 /help 查看指令列表。\n" ANSI_RESET, cmd);
    fflush(stdout);
}

// 主程式：連線建立與 select() 同時監聽 Socket 與 STDIN (含 Ctrl+D 偵測)
int main(int argc, char *argv[]) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stdin, NULL, _IONBF, 0);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_sigint);

    const char *server_host = "172.21.197.248";
    int port = DEFAULT_PORT;
    const char *init_nick = NULL;

    if (argc >= 2) server_host = argv[1];
    if (argc >= 3) port = atoi(argv[2]);
    if (argc >= 4) init_nick = argv[3];

    memset(&g_cli, 0, sizeof(g_cli));
    g_cli.sock_fd = -1;
    g_cli.state = STATE_LOBBY;

    int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sock_fd < 0) {
        perror("socket");
        return EXIT_FAILURE;
    }

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons((uint16_t)port);

    if (inet_pton(AF_INET, server_host, &serv_addr.sin_addr) <= 0) {
        struct hostent *he = gethostbyname(server_host);
        if (!he || !he->h_addr_list[0]) {
            fprintf(stderr, "[Client Error] 無法解析伺服器位址：%s\n", server_host);
            close(sock_fd);
            return EXIT_FAILURE;
        }
        memcpy(&serv_addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }

    if (connect(sock_fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        perror("connect");
        close(sock_fd);
        return EXIT_FAILURE;
    }

    g_cli.sock_fd = sock_fd;
    if (init_nick && strlen(init_nick) > 0) {
        safe_copy(g_cli.nickname, MAX_NICK_LEN, init_nick);
        send_request(MSG_REQ_NICK, init_nick);
    }

    fd_set rset;
    char recv_buf[MAX_LINE_LEN * 2];
    int recv_len = 0;
    bool stdin_open = true;

    while (g_client_running) {
        FD_ZERO(&rset);
        FD_SET(sock_fd, &rset);
        int max_fd = sock_fd;
        if (stdin_open) {
            FD_SET(STDIN_FILENO, &rset);
            if (STDIN_FILENO > max_fd) max_fd = STDIN_FILENO;
        }

        int nready = select(max_fd + 1, &rset, NULL, NULL, NULL);
        if (nready < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        if (FD_ISSET(sock_fd, &rset)) {
            char buf[1024];
            ssize_t n = recv(sock_fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) {
                printf(ANSI_RED "\n[連線中斷偵測] 與 Server 的連線已中斷 (Server 關閉或異常斷線)，Client 安全退出。\n" ANSI_RESET);
                break;
            }
            buf[n] = '\0';
            if (recv_len + n < (ssize_t)sizeof(recv_buf) - 1) {
                memcpy(recv_buf + recv_len, buf, (size_t)n + 1);
                recv_len += (int)n;
            }

            char *start = recv_buf;
            char *nl = NULL;
            while ((nl = strchr(start, '\n')) != NULL) {
                *nl = '\0';
                handle_server_response(start);
                start = nl + 1;
            }
            int rem = (int)strlen(start);
            memmove(recv_buf, start, (size_t)rem + 1);
            recv_len = rem;
        }

        if (stdin_open && FD_ISSET(STDIN_FILENO, &rset)) {
            char input_line[MAX_LINE_LEN];
            if (fgets(input_line, sizeof(input_line), stdin) == NULL) {
                printf(ANSI_YELLOW "\n[特殊按鍵偵測] 偵測到使用者按下 Ctrl+D (EOF)，正在通知 Server 正常離線並關閉程式...\n" ANSI_RESET);
                send_request(MSG_REQ_QUIT, "");
                stdin_open = false;
                break;
            }
            handle_user_input(input_line);
        }
    }

    if (g_client_running == 0) {
        printf(ANSI_YELLOW "\n[特殊按鍵偵測] 偵測到中斷訊號 (Ctrl+C)，正在通知 Server 正常離線...\n" ANSI_RESET);
        send_request(MSG_REQ_QUIT, "");
    }

    close(sock_fd);
    return EXIT_SUCCESS;
}
