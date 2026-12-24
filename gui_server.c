#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <stdarg.h>
#include <dirent.h>
#include <ctype.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>

#include "protocol.h"

typedef struct {
    bool active;
    bool is_online;
    int fd;
    int player_number;
    char nickname[MAX_NICK_LEN];
    int score;
    char hand[HAND_SIZE][MAX_WORD_LEN];
    int hand_count;
    bool dialog_granted;
    bool submitted_card;
    char chosen_word[MAX_WORD_LEN];
    bool voted;
    int vote_index;
} RoomPlayer;

typedef struct {
    char word[MAX_WORD_LEN];
    char owner_nick[MAX_NICK_LEN];
} PoolItem;

typedef struct {
    bool in_use;
    char room_id[MAX_ROOM_LEN];
    GameState state;
    int round_num;
    int storyteller_idx;
    char current_clue[MAX_CLUE_LEN];
    RoomPlayer players[MAX_PLAYERS_IN_ROOM];
    int player_count;
    int deck_indices[MAX_WORDS_DB];
    int deck_top;
    PoolItem pool[MAX_PLAYERS_IN_ROOM];
    int pool_count;
    time_t phase_deadline;
    bool warned_10s;
    time_t next_round_at;
    bool is_gui_room;
} Room;

typedef struct {
    bool connected;
    int fd;
    int global_order;
    char ip_port[64];
    char nickname[MAX_NICK_LEN];
    int room_idx;
    char recv_buf[MAX_LINE_LEN * 2];
    int recv_len;
} ClientConn;

// 全域變數與互斥鎖
static char g_words_db[MAX_WORDS_DB][MAX_WORD_LEN];
static int g_total_words = 0;
static char g_frames_db[MAX_WORDS_DB][MAX_WORD_LEN];
static int g_total_frames = 0;

static ClientConn g_clients[MAX_CLIENTS];
static Room g_rooms[MAX_ROOMS];
static int g_connect_seq = 0;
static int g_round_timeout = DEFAULT_TIMEOUT_SEC;
static volatile sig_atomic_t g_server_running = 1;

static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;

// 訊號處理器
static void handle_signal(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        g_server_running = 0;
    }
}

// 字串與封包發送輔助函式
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

static void trim_newline(char *s) {
    int len = (int)strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static void send_packet(int fd, MessageType type, const char *fmt, ...) {
    if (fd < 0) return;
    char payload[MAX_LINE_LEN];
    va_list args;
    va_start(args, fmt);
    vsnprintf(payload, sizeof(payload), fmt, args);
    va_end(args);

    for (int i = 0; payload[i] != '\0'; ++i) {
        if (payload[i] == '\n') payload[i] = '\x1F';
    }

    char packet[MAX_LINE_LEN + 32];
    int n = snprintf(packet, sizeof(packet), "%d|%s\n", (int)type, payload);
    if (n > 0) {
        send(fd, packet, (size_t)n, MSG_NOSIGNAL);
    }
}

static void broadcast_room_packet(const Room *room, int exclude_fd, MessageType type, const char *fmt, ...) {
    char payload[MAX_LINE_LEN];
    va_list args;
    va_start(args, fmt);
    vsnprintf(payload, sizeof(payload), fmt, args);
    va_end(args);

    for (int i = 0; i < room->player_count; ++i) {
        if (room->players[i].active && room->players[i].is_online &&
            room->players[i].fd >= 0 && room->players[i].fd != exclude_fd) {
            send_packet(room->players[i].fd, type, "%s", payload);
        }
    }
}

// 載入詞語資料庫 (500-1000 個不重複詞語)
static bool load_words_database(const char *filepath) {
    FILE *fp = fopen(filepath, "r");
    if (!fp) return false;

    char line[256];
    g_total_words = 0;
    while (fgets(line, sizeof(line), fp) && g_total_words < MAX_WORDS_DB) {
        trim_newline(line);
        if (strlen(line) == 0) continue;
        bool dup = false;
        for (int i = 0; i < g_total_words; ++i) {
            if (strcmp(g_words_db[i], line) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            safe_copy(g_words_db[g_total_words], MAX_WORD_LEN, line);
            g_total_words++;
        }
    }
    fclose(fp);
    return (g_total_words >= 500);
}

static bool is_gui_room_name(const char *name) {
    return (name != NULL && strncmp(name, "GUI_", 4) == 0);
}

static int cmp_frame_name(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

static bool has_valid_image_ext(const char *name) {
    if (!name || strchr(name, ':') != NULL) return false;
    size_t len = strlen(name);
    if (len < 5 || len >= MAX_WORD_LEN) return false;
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    char ext[16] = {0};
    size_t elen = strlen(dot);
    if (elen >= sizeof(ext)) return false;
    for (size_t i = 0; i < elen; ++i) {
        ext[i] = (char)tolower((unsigned char)dot[i]);
    }
    return (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0 || strcmp(ext, ".png") == 0);
}

static int load_frames_database(void) {
    const char *candidates[] = {"asset/spongebob_frames", "../spongebob_frames"};
    g_total_frames = 0;
    for (int c = 0; c < 2; ++c) {
        DIR *dir = opendir(candidates[c]);
        if (!dir) continue;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && g_total_frames < MAX_WORDS_DB) {
            if (has_valid_image_ext(ent->d_name)) {
                safe_copy(g_frames_db[g_total_frames], MAX_WORD_LEN, ent->d_name);
                g_total_frames++;
            }
        }
        closedir(dir);
        if (g_total_frames > 0) break;
    }
    if (g_total_frames > 1) {
        qsort(g_frames_db, (size_t)g_total_frames, MAX_WORD_LEN, cmp_frame_name);
    }
    return g_total_frames;
}

static void shuffle_room_deck(Room *room) {
    int deck_size = room->is_gui_room ? g_total_frames : g_total_words;
    if (deck_size <= 0) {
        room->deck_top = 0;
        return;
    }
    for (int i = 0; i < deck_size; ++i) {
        room->deck_indices[i] = i;
    }
    for (int i = deck_size - 1; i > 0; --i) {
        int j = rand() % (i + 1);
        int tmp = room->deck_indices[i];
        room->deck_indices[i] = room->deck_indices[j];
        room->deck_indices[j] = tmp;
    }
    room->deck_top = 0;
}

static void deal_cards_to_room(Room *room) {
    int deck_size = room->is_gui_room ? g_total_frames : g_total_words;
    if (deck_size <= 0) return;
    for (int i = 0; i < room->player_count; ++i) {
        RoomPlayer *p = &room->players[i];
        if (!p->active || !p->is_online) continue;
        while (p->hand_count < HAND_SIZE) {
            if (room->deck_top >= deck_size) {
                shuffle_room_deck(room);
            }
            const char *w = room->is_gui_room
                            ? g_frames_db[room->deck_indices[room->deck_top++]]
                            : g_words_db[room->deck_indices[room->deck_top++]];
            safe_copy(p->hand[p->hand_count], MAX_WORD_LEN, w);
            p->hand_count++;
        }
    }
}

static void sync_player_hand(const RoomPlayer *p) {
    if (!p->active || !p->is_online || p->fd < 0) return;
    char buf[MAX_LINE_LEN];
    int offset = snprintf(buf, sizeof(buf), "%d|%d", p->score, p->hand_count);
    for (int i = 0; i < p->hand_count; ++i) {
        offset += snprintf(buf + offset, sizeof(buf) - (size_t)offset, "|%s", p->hand[i]);
    }
    send_packet(p->fd, MSG_RES_HAND, "%s", buf);
}

static void sync_room_state_to_all(const Room *room) {
    const char *st_nick = (room->player_count > 0 && room->storyteller_idx < room->player_count)
                          ? room->players[room->storyteller_idx].nickname : "None";
    for (int i = 0; i < room->player_count; ++i) {
        const RoomPlayer *p = &room->players[i];
        if (!p->active || !p->is_online || p->fd < 0) continue;
        int is_st = (i == room->storyteller_idx) ? 1 : 0;
        send_packet(p->fd, MSG_RES_STATE, "%d|%d|%d|%s|%d",
                    (int)room->state, room->round_num, is_st, st_nick, g_round_timeout);
    }
}

static void broadcast_gui_scoreboard(const Room *room) {
    if (!room || !room->is_gui_room) return;
    char buf[MAX_LINE_LEN];
    int off = snprintf(buf, sizeof(buf), "[SCOREBOARD]");
    for (int i = 0; i < room->player_count; ++i) {
        const RoomPlayer *p = &room->players[i];
        if (!p->active) continue;
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "|%s:%d", p->nickname, p->score);
    }
    broadcast_room_packet(room, -1, MSG_RES_INFO, "%s", buf);
}

static int count_online_in_room(const Room *room) {
    int c = 0;
    for (int i = 0; i < room->player_count; ++i) {
        if (room->players[i].active && room->players[i].is_online) c++;
    }
    return c;
}

// 進階功能 1：對局狀態保存與讀取 (Save / Load Unfinished Match State)
static bool save_room_to_file(const Room *room, char *out_path, size_t path_sz) {
    mkdir("saves", 0755);
    snprintf(out_path, path_sz, "saves/room_%s.sav", room->room_id);
    FILE *fp = fopen(out_path, "w");
    if (!fp) return false;

    fprintf(fp, "ROOM_ID %s\n", room->room_id);
    fprintf(fp, "ROUND_NUM %d\n", room->round_num);
    fprintf(fp, "STORYTELLER_IDX %d\n", room->storyteller_idx);
    fprintf(fp, "DECK_TOP %d\n", room->deck_top);
    fprintf(fp, "PLAYERS %d\n", room->player_count);
    for (int i = 0; i < room->player_count; ++i) {
        const RoomPlayer *p = &room->players[i];
        fprintf(fp, "%s\t%d\t%d", p->nickname, p->score, p->hand_count);
        for (int j = 0; j < p->hand_count; ++j) {
            fprintf(fp, "\t%s", p->hand[j]);
        }
        fprintf(fp, "\n");
    }
    fclose(fp);
    return true;
}

static bool load_room_from_file(Room *room, const char *target_room_id) {
    char path[128];
    snprintf(path, sizeof(path), "saves/room_%s.sav", target_room_id);
    FILE *fp = fopen(path, "r");
    if (!fp) return false;

    char line[MAX_LINE_LEN];
    char r_id[MAX_ROOM_LEN];
    int round_num = 1, st_idx = 0, deck_top = 0, p_count = 0;

    if (!fgets(line, sizeof(line), fp) || sscanf(line, "ROOM_ID %31s", r_id) != 1) { fclose(fp); return false; }
    if (!fgets(line, sizeof(line), fp) || sscanf(line, "ROUND_NUM %d", &round_num) != 1) { fclose(fp); return false; }
    if (!fgets(line, sizeof(line), fp) || sscanf(line, "STORYTELLER_IDX %d", &st_idx) != 1) { fclose(fp); return false; }
    if (!fgets(line, sizeof(line), fp) || sscanf(line, "DECK_TOP %d", &deck_top) != 1) { fclose(fp); return false; }
    if (!fgets(line, sizeof(line), fp) || sscanf(line, "PLAYERS %d", &p_count) != 1) { fclose(fp); return false; }

    for (int i = 0; i < p_count && i < MAX_PLAYERS_IN_ROOM; ++i) {
        if (!fgets(line, sizeof(line), fp)) break;
        trim_newline(line);
        char *saveptr = NULL;
        char *nick = strtok_r(line, "\t", &saveptr);
        char *score_s = strtok_r(NULL, "\t", &saveptr);
        char *hcnt_s = strtok_r(NULL, "\t", &saveptr);
        if (!nick || !score_s || !hcnt_s) continue;

        for (int j = 0; j < room->player_count; ++j) {
            if (strcmp(room->players[j].nickname, nick) == 0) {
                room->players[j].score = atoi(score_s);
                int hc = atoi(hcnt_s);
                if (hc > HAND_SIZE) hc = HAND_SIZE;
                room->players[j].hand_count = 0;
                for (int k = 0; k < hc; ++k) {
                    char *w = strtok_r(NULL, "\t", &saveptr);
                    if (w) {
                        safe_copy(room->players[j].hand[room->players[j].hand_count++], MAX_WORD_LEN, w);
                    }
                }
                break;
            }
        }
    }
    fclose(fp);

    room->round_num = round_num;
    if (room->player_count > 0) {
        room->storyteller_idx = st_idx % room->player_count;
    }
    return true;
}

// 遊戲核心流程與 Dialog Control 實作
static void start_round(Room *room);
static void transition_to_others_submit(Room *room);
static void transition_to_voting(Room *room);
static void evaluate_round_scores(Room *room);

static void start_round(Room *room) {
    room->next_round_at = 0;

    if (count_online_in_room(room) < MIN_PLAYERS_TO_PLAY) {
        room->state = STATE_WAITING;
        sync_room_state_to_all(room);
        char save_path[128];
        save_room_to_file(room, save_path, sizeof(save_path));
        broadcast_room_packet(room, -1, MSG_RES_INFO,
            "[系統通知] 房間內在線玩家不足 3 人，對局已自動保存至 %s 並回到等待狀態。", save_path);
        return;
    }

    deal_cards_to_room(room);

    room->pool_count = 0;
    room->current_clue[0] = '\0';
    for (int i = 0; i < room->player_count; ++i) {
        room->players[i].dialog_granted = false;
        room->players[i].submitted_card = false;
        room->players[i].chosen_word[0] = '\0';
        room->players[i].voted = false;
        room->players[i].vote_index = -1;
    }

    for (int step = 0; step < room->player_count; ++step) {
        int idx = (room->storyteller_idx + step) % room->player_count;
        if (room->players[idx].active && room->players[idx].is_online) {
            room->storyteller_idx = idx;
            break;
        }
    }

    room->state = STATE_STORYTELLER_TURN;
    room->phase_deadline = time(NULL) + g_round_timeout;
    room->warned_10s = false;

    char save_path[128];
    save_room_to_file(room, save_path, sizeof(save_path));

    RoomPlayer *st = &room->players[room->storyteller_idx];
    st->dialog_granted = true;

    broadcast_room_packet(room, -1, MSG_RES_INFO,
        "\n================================================\n"
        "  [房間 %s] 第 %d 回合開始！(對局進度已自動保存至 %s)\n"
        "  本回合說書人：【%s (Player %d)】\n"
        "================================================",
        room->room_id, room->round_num, save_path, st->nickname, st->player_number);

    sync_room_state_to_all(room);
    for (int i = 0; i < room->player_count; ++i) {
        if (!room->players[i].active || !room->players[i].is_online) continue;
        sync_player_hand(&room->players[i]);
        if (i == room->storyteller_idx) {
            send_packet(room->players[i].fd, MSG_RES_DIALOG, "%d|%d|%s",
                (int)MSG_REQ_STORY, room->players[i].hand_count,
                "現在輪到您擔任說書人！請輸入：/story <手牌編號1-6> <一句描述>");
        } else {
            send_packet(room->players[i].fd, MSG_RES_INFO,
                "[對話控制等待] 目前輪到說書人【%s】出題（限時 %d 秒），請稍候...",
                st->nickname, g_round_timeout);
        }
    }
    broadcast_gui_scoreboard(room);
}

static void transition_to_others_submit(Room *room) {
    room->state = STATE_OTHERS_SUBMIT;
    room->phase_deadline = time(NULL) + g_round_timeout;
    room->warned_10s = false;

    RoomPlayer *st = &room->players[room->storyteller_idx];
    st->dialog_granted = false;

    broadcast_room_packet(room, -1, MSG_RES_CLUE, "%s|%s", st->nickname, room->current_clue);
    sync_room_state_to_all(room);

    for (int i = 0; i < room->player_count; ++i) {
        RoomPlayer *p = &room->players[i];
        if (!p->active || !p->is_online) continue;
        if (i == room->storyteller_idx) {
            send_packet(p->fd, MSG_RES_INFO,
                "[對話控制等待] 您的描述已公布！正在等待其他玩家從手牌選擇混淆的詞語...");
        } else {
            p->dialog_granted = true;
            sync_player_hand(p);
            send_packet(p->fd, MSG_RES_DIALOG, "%d|%d|%s",
                (int)MSG_REQ_PICK, p->hand_count,
                "現在輪到您行動！請從手牌選擇一張混淆詞語牌：/pick <手牌編號1-6>");
        }
    }
}

static bool check_all_others_submitted(const Room *room) {
    for (int i = 0; i < room->player_count; ++i) {
        if (!room->players[i].active || !room->players[i].is_online) continue;
        if (i == room->storyteller_idx) continue;
        if (!room->players[i].submitted_card) return false;
    }
    return true;
}

static void transition_to_voting(Room *room) {
    room->state = STATE_VOTING;
    room->phase_deadline = time(NULL) + g_round_timeout;
    room->warned_10s = false;
    room->pool_count = 0;

    for (int i = 0; i < room->player_count; ++i) {
        RoomPlayer *p = &room->players[i];
        p->dialog_granted = false;
        if (p->submitted_card && strlen(p->chosen_word) > 0) {
            safe_copy(room->pool[room->pool_count].word, MAX_WORD_LEN, p->chosen_word);
            safe_copy(room->pool[room->pool_count].owner_nick, MAX_NICK_LEN, p->nickname);
            room->pool_count++;
        }
    }

    for (int i = room->pool_count - 1; i > 0; --i) {
        int j = rand() % (i + 1);
        PoolItem tmp = room->pool[i];
        room->pool[i] = room->pool[j];
        room->pool[j] = tmp;
    }

    sync_room_state_to_all(room);

    for (int i = 0; i < room->player_count; ++i) {
        RoomPlayer *p = &room->players[i];
        if (!p->active || !p->is_online) continue;

        int self_pool_idx = -1;
        for (int k = 0; k < room->pool_count; ++k) {
            if (strcmp(room->pool[k].owner_nick, p->nickname) == 0) {
                self_pool_idx = k + 1;
                break;
            }
        }

        char buf[MAX_LINE_LEN];
        int off = snprintf(buf, sizeof(buf), "%d|%d", room->pool_count, self_pool_idx);
        for (int k = 0; k < room->pool_count; ++k) {
            off += snprintf(buf + off, sizeof(buf) - (size_t)off, "|%s", room->pool[k].word);
        }
        send_packet(p->fd, MSG_RES_POOL, "%s", buf);

        if (i == room->storyteller_idx) {
            send_packet(p->fd, MSG_RES_INFO,
                "[對話控制等待] 詞語已打亂公布！您是說書人無須投票，請等待其他玩家投票猜測...");
        } else {
            p->dialog_granted = true;
            send_packet(p->fd, MSG_RES_DIALOG, "%d|%d|%s",
                (int)MSG_REQ_VOTE, room->pool_count,
                "現在輪到您投票猜測哪一個詞是說書人的！請輸入：/vote <編號1-N>");
        }
    }
}

static bool check_all_others_voted(const Room *room) {
    for (int i = 0; i < room->player_count; ++i) {
        if (!room->players[i].active || !room->players[i].is_online) continue;
        if (i == room->storyteller_idx) continue;
        if (!room->players[i].voted) return false;
    }
    return true;
}

static void evaluate_round_scores(Room *room) {
    RoomPlayer *st = &room->players[room->storyteller_idx];
    int st_pool_idx = -1;
    for (int k = 0; k < room->pool_count; ++k) {
        if (strcmp(room->pool[k].owner_nick, st->nickname) == 0) {
            st_pool_idx = k;
            break;
        }
    }

    int valid_voters = 0;
    int correct_guessers = 0;
    bool has_voted[MAX_PLAYERS_IN_ROOM] = {false};
    int base_pts[MAX_PLAYERS_IN_ROOM] = {0};
    int bonus_pts[MAX_PLAYERS_IN_ROOM] = {0};

    for (int i = 0; i < room->player_count; ++i) {
        room->players[i].dialog_granted = false;
        if (i == room->storyteller_idx) continue;
        if (room->players[i].active && room->players[i].voted &&
            room->players[i].vote_index >= 0 && room->players[i].vote_index < room->pool_count) {
            has_voted[i] = true;
            valid_voters++;
            if (room->players[i].vote_index == st_pool_idx) {
                correct_guessers++;
            }
        }
    }

    if (valid_voters < 2) {
        base_pts[room->storyteller_idx] += 3;
    } else {
        bool all_same = (correct_guessers == 0 || correct_guessers == valid_voters);
        if (all_same) {
            for (int i = 0; i < room->player_count; ++i) {
                if (i == room->storyteller_idx) continue;
                if (has_voted[i]) {
                    base_pts[i] += 2;
                }
            }
        } else {
            base_pts[room->storyteller_idx] += 3;
            for (int i = 0; i < room->player_count; ++i) {
                if (i == room->storyteller_idx) continue;
                if (has_voted[i] && room->players[i].vote_index == st_pool_idx) {
                    base_pts[i] += 3;
                }
            }
        }

        for (int i = 0; i < room->player_count; ++i) {
            if (i == room->storyteller_idx || !has_voted[i]) continue;
            int v = room->players[i].vote_index;
            if (v >= 0 && v < room->pool_count && v != st_pool_idx) {
                const char *owner = room->pool[v].owner_nick;
                for (int j = 0; j < room->player_count; ++j) {
                    if (j != i && strcmp(room->players[j].nickname, owner) == 0) {
                        if (has_voted[j]) {
                            bonus_pts[j] += 1;
                        }
                        break;
                    }
                }
            }
        }
    }

    for (int i = 0; i < room->player_count; ++i) {
        room->players[i].score += base_pts[i] + bonus_pts[i];
    }

    char report[MAX_LINE_LEN];
    int off = 0;
    if (room->is_gui_room) {
        off += snprintf(report + off, sizeof(report) - (size_t)off,
            "\n==================== [第 %d 回合結算報告] ====================\n"
            "說書人【%s】的描述：「%s」\n"
            "說書人的正確圖片：第 (%d) 張\n\n[各圖片出牌者揭曉]：\n",
            room->round_num, st->nickname, room->current_clue, st_pool_idx + 1);

        for (int k = 0; k < room->pool_count; ++k) {
            off += snprintf(report + off, sizeof(report) - (size_t)off,
                "  (%d) 圖片 #%d —— 出牌者：【%s】%s\n",
                k + 1, k + 1, room->pool[k].owner_nick,
                (k == st_pool_idx) ? " (★說書人正解)" : "");
        }
    } else {
        off += snprintf(report + off, sizeof(report) - (size_t)off,
            "\n==================== [第 %d 回合結算報告] ====================\n"
            "說書人【%s】的描述：「%s」\n"
            "說書人的正確詞語牌：(%d) 【%s】\n\n[各詞語牌出牌者揭曉]：\n",
            room->round_num, st->nickname, room->current_clue, st_pool_idx + 1, st->chosen_word);

        for (int k = 0; k < room->pool_count; ++k) {
            off += snprintf(report + off, sizeof(report) - (size_t)off,
                "  (%d) 「%s」 —— 出牌者：【%s】%s\n",
                k + 1, room->pool[k].word, room->pool[k].owner_nick,
                (k == st_pool_idx) ? " (★說書人正解)" : "");
        }
    }

    off += snprintf(report + off, sizeof(report) - (size_t)off, "\n[各玩家得分與累計總分 (達 %d 分獲勝)]：\n", WINNING_SCORE);
    if (valid_voters < 2) {
        off += snprintf(report + off, sizeof(report) - (size_t)off,
            "  (本回合有效投票人數不足 2 人，說書人得 3 分，其餘玩家不得分)\n");
    }
    for (int i = 0; i < room->player_count; ++i) {
        off += snprintf(report + off, sizeof(report) - (size_t)off,
            "  * Player %d【%s】：總分：%d (本回基礎 +%d 分，混淆成功 +%d 分)%s\n",
            room->players[i].player_number, room->players[i].nickname,
            room->players[i].score, base_pts[i], bonus_pts[i],
            (i != room->storyteller_idx && !has_voted[i]) ? " [棄權不得分]" : "");
    }
    off += snprintf(report + off, sizeof(report) - (size_t)off,
        "==============================================================");

    broadcast_room_packet(room, -1, MSG_RES_RESULT, "%s", report);
    broadcast_gui_scoreboard(room);

    int winner_idx = -1;
    int max_score = -1;
    for (int i = 0; i < room->player_count; ++i) {
        if (room->players[i].score >= WINNING_SCORE && room->players[i].score > max_score) {
            max_score = room->players[i].score;
            winner_idx = i;
        }
    }

    if (winner_idx != -1) {
        room->state = STATE_GAME_OVER;
        sync_room_state_to_all(room);
        broadcast_room_packet(room, -1, MSG_RES_GAMEOVER, "%s|%d",
            room->players[winner_idx].nickname, room->players[winner_idx].score);

        for (int i = 0; i < room->player_count; ++i) {
            room->players[i].score = 0;
            room->players[i].hand_count = 0;
        }
        broadcast_gui_scoreboard(room);
        shuffle_room_deck(room);
        room->round_num = 1;
        return;
    }

    room->storyteller_idx = (room->storyteller_idx + 1) % room->player_count;
    room->round_num++;
    room->state = STATE_ROUND_WAIT;
    room->next_round_at = time(NULL) + 5;
    sync_room_state_to_all(room);
    broadcast_room_packet(room, -1, MSG_RES_INFO,
        "⏳ [回合結算] 5 秒後將自動進入第 %d 回合...", room->round_num);
}

// 進階功能 2：動態斷線偵測與離開房間處理 (Event: Normal / Abnormal Disconnect)
static void remove_client_from_room_locked(int client_idx, bool is_abnormal_disconnect) {
    ClientConn *cli = &g_clients[client_idx];
    int r_idx = cli->room_idx;
    if (r_idx < 0 || r_idx >= MAX_ROOMS || !g_rooms[r_idx].in_use) {
        cli->room_idx = -1;
        return;
    }

    Room *room = &g_rooms[r_idx];
    int p_idx = -1;
    for (int i = 0; i < room->player_count; ++i) {
        if (room->players[i].fd == cli->fd) {
            p_idx = i;
            break;
        }
    }

    cli->room_idx = -1;
    if (p_idx == -1) return;

    char leaving_nick[MAX_NICK_LEN];
    safe_copy(leaving_nick, sizeof(leaving_nick), room->players[p_idx].nickname);
    bool was_storyteller = (p_idx == room->storyteller_idx);

    for (int i = p_idx; i < room->player_count - 1; ++i) {
        room->players[i] = room->players[i + 1];
        room->players[i].player_number = i + 1;
    }
    room->player_count--;

    if (room->player_count == 0) {
        room->state = STATE_WAITING;
        return;
    }

    if (p_idx < room->storyteller_idx) {
        room->storyteller_idx--;
    } else if (room->storyteller_idx >= room->player_count) {
        room->storyteller_idx = 0;
    }

    broadcast_room_packet(room, -1, MSG_RES_INFO,
        "[動態斷線偵測] 玩家【%s】已%s，Server 自動排除該玩家並無縫調整對局狀態！",
        leaving_nick, is_abnormal_disconnect ? "異常斷線" : "離開房間");
    broadcast_gui_scoreboard(room);

    if (room->state == STATE_STORYTELLER_TURN ||
        room->state == STATE_OTHERS_SUBMIT ||
        room->state == STATE_VOTING ||
        room->state == STATE_ROUND_WAIT) {
        if (count_online_in_room(room) < MIN_PLAYERS_TO_PLAY) {
            start_round(room);
        } else if (was_storyteller && room->state == STATE_STORYTELLER_TURN) {
            broadcast_room_packet(room, -1, MSG_RES_INFO,
                "[無縫接續] 原說書人離線，Server 自動切換至下一位說書人重新發起本回合！");
            start_round(room);
        } else if (room->state == STATE_OTHERS_SUBMIT && check_all_others_submitted(room)) {
            transition_to_voting(room);
        } else if (room->state == STATE_VOTING && check_all_others_voted(room)) {
            evaluate_round_scores(room);
        }
    }
}

// 進階功能 3：回合倒數與防呆機制專責 POSIX Thread (Multi-threaded Timer)
// 符合專題說明第 3 頁：「建議用 threads 來實作」與第 2 頁「timeout 事件處理」
static void* timer_watchdog_thread(void *arg) {
    (void)arg;
    while (g_server_running) {
        sleep(1);
        pthread_mutex_lock(&g_state_mutex);
        time_t now = time(NULL);

        for (int r = 0; r < MAX_ROOMS; ++r) {
            Room *room = &g_rooms[r];
            if (!room->in_use) continue;

            if (room->state == STATE_ROUND_WAIT) {
                if (now >= room->next_round_at) {
                    room->next_round_at = 0;
                    start_round(room);
                }
                continue;
            }

            if (room->state != STATE_STORYTELLER_TURN &&
                room->state != STATE_OTHERS_SUBMIT &&
                room->state != STATE_VOTING) {
                continue;
            }

            long rem = (long)(room->phase_deadline - now);
            if (rem <= 10 && rem > 0 && !room->warned_10s) {
                room->warned_10s = true;
                broadcast_room_packet(room, -1, MSG_RES_TIMER, "%ld", rem);
            }

            if (rem <= 0) {
                if (room->state == STATE_STORYTELLER_TURN) {
                    RoomPlayer *st = &room->players[room->storyteller_idx];
                    if (st->hand_count == 0) deal_cards_to_room(room);
                    safe_copy(st->chosen_word, MAX_WORD_LEN, st->hand[0]);
                    for (int k = 0; k < st->hand_count - 1; ++k) {
                        safe_copy(st->hand[k], MAX_WORD_LEN, st->hand[k + 1]);
                    }
                    st->hand_count--;
                    st->submitted_card = true;
                    safe_copy(room->current_clue, MAX_CLUE_LEN, "時光流轉中令人難忘的神秘瞬間");

                    broadcast_room_packet(room, -1, MSG_RES_INFO,
                        "⌛ [超時防呆觸發] 說書人【%s】超時未出題，Server 已自動代出第一張手牌並產生描述！",
                        st->nickname);
                    transition_to_others_submit(room);

                } else if (room->state == STATE_OTHERS_SUBMIT) {
                    for (int i = 0; i < room->player_count; ++i) {
                        RoomPlayer *p = &room->players[i];
                        if (!p->active || !p->is_online || i == room->storyteller_idx) continue;
                        if (!p->submitted_card) {
                            if (p->hand_count == 0) deal_cards_to_room(room);
                            safe_copy(p->chosen_word, MAX_WORD_LEN, p->hand[0]);
                            for (int k = 0; k < p->hand_count - 1; ++k) {
                                safe_copy(p->hand[k], MAX_WORD_LEN, p->hand[k + 1]);
                            }
                            p->hand_count--;
                            p->submitted_card = true;
                            p->dialog_granted = false;
                            broadcast_room_packet(room, -1, MSG_RES_INFO,
                                "⌛ [超時防呆觸發] 玩家【%s】超時未選牌，Server 已自動代出其第一張手牌！",
                                p->nickname);
                        }
                    }
                    transition_to_voting(room);

                } else if (room->state == STATE_VOTING) {
                    for (int i = 0; i < room->player_count; ++i) {
                        RoomPlayer *p = &room->players[i];
                        if (!p->active || !p->is_online || i == room->storyteller_idx) continue;
                        if (!p->voted) {
                            p->voted = true;
                            p->vote_index = -1;
                            p->dialog_granted = false;
                            broadcast_room_packet(room, -1, MSG_RES_INFO,
                                "⌛ [超時防呆觸發] 玩家【%s】超時未投票，Server 自動判定本回合棄權！",
                                p->nickname);
                        }
                    }
                    evaluate_round_scores(room);
                }
            }
        }
        pthread_mutex_unlock(&g_state_mutex);
    }
    return NULL;
}

// Stateful Server 協定訊息分派器 (State-Message Type Matrix Handler)
static void handle_client_packet_locked(int client_idx, char *line) {
    ClientConn *cli = &g_clients[client_idx];
    trim_newline(line);
    if (strlen(line) == 0) return;

    char *bar = strchr(line, '|');
    int msg_code = 0;
    char *params = "";
    if (bar) {
        *bar = '\0';
        msg_code = atoi(line);
        params = bar + 1;
    } else {
        msg_code = atoi(line);
    }

    GameState cur_state = STATE_LOBBY;
    Room *room = NULL;
    int p_idx = -1;
    if (cli->room_idx >= 0 && cli->room_idx < MAX_ROOMS && g_rooms[cli->room_idx].in_use) {
        room = &g_rooms[cli->room_idx];
        cur_state = room->state;
        for (int i = 0; i < room->player_count; ++i) {
            if (room->players[i].fd == cli->fd) {
                p_idx = i;
                break;
            }
        }
    }

    switch ((MessageType)msg_code) {

        case MSG_REQ_NICK: {
            if (cur_state == STATE_ROUND_WAIT) {
                send_packet(cli->fd, MSG_RES_ERROR, "101|回合結算等待階段（5 秒），暫時禁止更改暱稱");
                return;
            }
            if (strlen(params) == 0) {
                send_packet(cli->fd, MSG_RES_ERROR, "101|暱稱參數不可為空");
                return;
            }
            for (int i = 0; i < MAX_CLIENTS; ++i) {
                if (g_clients[i].connected && i != client_idx &&
                    strcmp(g_clients[i].nickname, params) == 0) {
                    send_packet(cli->fd, MSG_RES_ERROR, "101|暱稱「%s」已被其他玩家使用", params);
                    return;
                }
            }
            char old_nick[MAX_NICK_LEN];
            safe_copy(old_nick, sizeof(old_nick), cli->nickname);
            safe_copy(cli->nickname, sizeof(cli->nickname), params);
            if (room && p_idx >= 0) {
                safe_copy(room->players[p_idx].nickname, MAX_NICK_LEN, params);
                broadcast_room_packet(room, -1, MSG_RES_INFO,
                    "[房間通知] 玩家【%s】已將暱稱更新為【%s】！", old_nick, cli->nickname);
                broadcast_gui_scoreboard(room);
            } else {
                send_packet(cli->fd, MSG_RES_INFO, "[系統通知] 您的自訂暱稱已設定為：【%s】", cli->nickname);
            }
            return;
        }

        case MSG_REQ_ROOMS: {
            if (cur_state == STATE_ROUND_WAIT) {
                send_packet(cli->fd, MSG_RES_ERROR, "102|回合結算等待階段（5 秒），暫時禁止查詢房間列表");
                return;
            }
            char buf[MAX_LINE_LEN];
            int off = snprintf(buf, sizeof(buf), "\n---------------- [Server 多房間並行列表] ----------------\n");
            int cnt = 0;
            for (int r = 0; r < MAX_ROOMS; ++r) {
                if (g_rooms[r].in_use && g_rooms[r].player_count > 0) {
                    cnt++;
                    off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                        "  * [%s] 房間【%s】 | 玩家數: %d/%d | 狀態: %s\n",
                        g_rooms[r].is_gui_room ? "GUI" : "CLI",
                        g_rooms[r].room_id, count_online_in_room(&g_rooms[r]),
                        MAX_PLAYERS_IN_ROOM, state_to_str(g_rooms[r].state));
                }
            }
            if (cnt == 0) {
                off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                    "  (目前尚無開啟的房間，請使用 /join <房間名> 建立新房間)\n");
            }
            off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                "---------------------------------------------------------");
            send_packet(cli->fd, MSG_RES_INFO, "%s", buf);
            return;
        }

        case MSG_REQ_JOIN: {
            if (cur_state != STATE_LOBBY) {
                send_packet(cli->fd, MSG_RES_ERROR, "103|您已在房間【%s】中，請先輸入 /leave 離開", room->room_id);
                return;
            }
            if (strlen(params) == 0) {
                send_packet(cli->fd, MSG_RES_ERROR, "103|請提供房間名稱");
                return;
            }

            if (is_gui_room_name(params) && g_total_frames < MIN_PLAYERS_TO_PLAY * HAND_SIZE) {
                send_packet(cli->fd, MSG_RES_ERROR, "103|海綿寶寶圖片牌庫數量不足，無法建立 GUI 房間");
                return;
            }

            int target_r = -1;
            for (int r = 0; r < MAX_ROOMS; ++r) {
                if (g_rooms[r].in_use && strcmp(g_rooms[r].room_id, params) == 0) {
                    target_r = r;
                    break;
                }
            }
            if (target_r == -1) {
                for (int r = 0; r < MAX_ROOMS; ++r) {
                    if (!g_rooms[r].in_use || g_rooms[r].player_count == 0) {
                        target_r = r;
                        memset(&g_rooms[r], 0, sizeof(Room));
                        g_rooms[r].in_use = true;
                        g_rooms[r].is_gui_room = is_gui_room_name(params);
                        safe_copy(g_rooms[r].room_id, MAX_ROOM_LEN, params);
                        g_rooms[r].state = STATE_WAITING;
                        g_rooms[r].round_num = 1;
                        g_rooms[r].storyteller_idx = 0;
                        shuffle_room_deck(&g_rooms[r]);
                        break;
                    }
                }
            }
            if (target_r == -1) {
                send_packet(cli->fd, MSG_RES_ERROR, "103|伺服器房間數量已達上限");
                return;
            }

            Room *tr = &g_rooms[target_r];
            if (tr->state != STATE_WAITING && tr->state != STATE_GAME_OVER) {
                send_packet(cli->fd, MSG_RES_ERROR, "103|房間【%s】正在遊戲進行中，無法中途加入", tr->room_id);
                return;
            }
            if (tr->player_count >= MAX_PLAYERS_IN_ROOM) {
                send_packet(cli->fd, MSG_RES_ERROR, "103|房間【%s】人數已滿", tr->room_id);
                return;
            }

            int idx = tr->player_count++;
            RoomPlayer *np = &tr->players[idx];
            memset(np, 0, sizeof(RoomPlayer));
            np->active = true;
            np->is_online = true;
            np->fd = cli->fd;
            np->player_number = idx + 1;
            safe_copy(np->nickname, MAX_NICK_LEN, cli->nickname);
            np->vote_index = -1;

            cli->room_idx = target_r;

            char role_desc[128];
            if (np->player_number == 1) {
                snprintf(role_desc, sizeof(role_desc), "Player 1 (第一個加入的玩家 / 房主，首局預設說書人)");
            } else if (np->player_number == 2) {
                snprintf(role_desc, sizeof(role_desc), "Player 2 (第二個加入的玩家，妙語說書人需至少 3 人，請等待第 3 位玩家加入)");
            } else {
                snprintf(role_desc, sizeof(role_desc), "Player %d (第 %d 個加入的玩家，人數已達標，可隨時輸入 /start 開始對局！)",
                         np->player_number, np->player_number);
            }

            send_packet(cli->fd, MSG_RES_ROOM_JOIN, "%s|%d|%d|%s",
                        tr->room_id, np->player_number, tr->player_count, role_desc);
            sync_room_state_to_all(tr);

            broadcast_room_packet(tr, cli->fd, MSG_RES_INFO,
                "[房間通知] 玩家【%s】作為 Player %d (第 %d 位玩家) 加入了房間【%s】！(目前共 %d 人)",
                np->nickname, np->player_number, np->player_number, tr->room_id, tr->player_count);
            broadcast_gui_scoreboard(tr);
            return;
        }

        case MSG_REQ_LEAVE: {
            if (cur_state == STATE_LOBBY) {
                send_packet(cli->fd, MSG_RES_ERROR, "104|您目前在大廳中，尚未加入任何房間");
                return;
            }
            remove_client_from_room_locked(client_idx, false);
            send_packet(cli->fd, MSG_RES_STATE, "%d|0|0|None|%d", (int)STATE_LOBBY, g_round_timeout);
            send_packet(cli->fd, MSG_RES_INFO, "[系統通知] 您已離開房間返回大廳 (STATE_LOBBY)。");
            return;
        }

        case MSG_REQ_SURRENDER: {
            if (!room || (cur_state != STATE_STORYTELLER_TURN &&
                          cur_state != STATE_OTHERS_SUBMIT &&
                          cur_state != STATE_VOTING &&
                          cur_state != STATE_ROUND_WAIT)) {
                send_packet(cli->fd, MSG_RES_ERROR, "112|目前沒有進行中的對局可供認輸");
                return;
            }
            broadcast_room_packet(room, -1, MSG_RES_INFO,
                "🏳️ [認輸宣告] 玩家【%s (Player %d)】在未輪到行動或對局中途宣布認輸！",
                room->players[p_idx].nickname, room->players[p_idx].player_number);

            int best_idx = -1, best_score = -1;
            for (int i = 0; i < room->player_count; ++i) {
                if (i == p_idx) continue;
                if (room->players[i].score > best_score) {
                    best_score = room->players[i].score;
                    best_idx = i;
                }
            }
            room->next_round_at = 0;
            room->state = STATE_GAME_OVER;
            sync_room_state_to_all(room);
            if (best_idx != -1) {
                broadcast_room_packet(room, -1, MSG_RES_GAMEOVER, "%s|%d",
                    room->players[best_idx].nickname, room->players[best_idx].score);
            }
            for (int i = 0; i < room->player_count; ++i) {
                room->players[i].score = 0;
                room->players[i].hand_count = 0;
            }
            broadcast_gui_scoreboard(room);
            shuffle_room_deck(room);
            room->round_num = 1;
            return;
        }

        case MSG_REQ_START: {
            if (!room || (cur_state != STATE_WAITING && cur_state != STATE_GAME_OVER)) {
                send_packet(cli->fd, MSG_RES_ERROR, "105|目前狀態 (%s) 無法執行 /start", state_to_str(cur_state));
                return;
            }
            if (count_online_in_room(room) < MIN_PLAYERS_TO_PLAY) {
                send_packet(cli->fd, MSG_RES_ERROR, "105|妙語說書人至少需要 %d 位玩家才能開始 (目前 %d 人)",
                            MIN_PLAYERS_TO_PLAY, count_online_in_room(room));
                return;
            }
            start_round(room);
            return;
        }

        case MSG_REQ_STORY: {
            if (!room || cur_state != STATE_STORYTELLER_TURN || p_idx != room->storyteller_idx ||
                !room->players[p_idx].dialog_granted) {
                send_packet(cli->fd, MSG_RES_ERROR,
                    "106|[Dialog Control 拒絕] Server 尚未授權您擔任說書人出題，忽略此遊戲行動！");
                return;
            }
            char *sep = strchr(params, '|');
            if (!sep) {
                send_packet(cli->fd, MSG_RES_ERROR, "106|參數格式錯誤，應為 <card_idx>|<clue>");
                return;
            }
            *sep = '\0';
            int card_idx = atoi(params);
            char *clue = sep + 1;
            RoomPlayer *st = &room->players[p_idx];

            if (card_idx < 1 || card_idx > st->hand_count || strlen(clue) == 0) {
                send_packet(cli->fd, MSG_RES_ERROR, "106|手牌編號 (1~%d) 或描述無效", st->hand_count);
                return;
            }

            safe_copy(st->chosen_word, MAX_WORD_LEN, st->hand[card_idx - 1]);
            for (int k = card_idx - 1; k < st->hand_count - 1; ++k) {
                safe_copy(st->hand[k], MAX_WORD_LEN, st->hand[k + 1]);
            }
            st->hand_count--;
            st->submitted_card = true;
            safe_copy(room->current_clue, MAX_CLUE_LEN, clue);

            sync_player_hand(st);
            if (room->is_gui_room) {
                send_packet(cli->fd, MSG_RES_INFO,
                    "[系統確認] 您已選出第 %d 張圖片並送出描述：「%s」。", card_idx, room->current_clue);
            } else {
                send_packet(cli->fd, MSG_RES_INFO,
                    "[系統確認] 您已選出詞語牌「%s」並送出描述：「%s」。", st->chosen_word, room->current_clue);
            }
            transition_to_others_submit(room);
            return;
        }

        case MSG_REQ_PICK: {
            if (!room || cur_state != STATE_OTHERS_SUBMIT || p_idx == room->storyteller_idx ||
                !room->players[p_idx].dialog_granted) {
                send_packet(cli->fd, MSG_RES_ERROR,
                    "107|[Dialog Control 拒絕] 目前未輪到您提交混淆詞語牌，Server 忽略此行動！");
                return;
            }
            RoomPlayer *p = &room->players[p_idx];
            int card_idx = atoi(params);
            if (card_idx < 1 || card_idx > p->hand_count) {
                send_packet(cli->fd, MSG_RES_ERROR, "107|手牌編號無效 (應為 1~%d)", p->hand_count);
                return;
            }

            safe_copy(p->chosen_word, MAX_WORD_LEN, p->hand[card_idx - 1]);
            for (int k = card_idx - 1; k < p->hand_count - 1; ++k) {
                safe_copy(p->hand[k], MAX_WORD_LEN, p->hand[k + 1]);
            }
            p->hand_count--;
            p->submitted_card = true;
            p->dialog_granted = false;

            sync_player_hand(p);
            if (room->is_gui_room) {
                send_packet(cli->fd, MSG_RES_INFO, "[系統確認] 您已成功交出第 %d 張混淆圖片！", card_idx);
            } else {
                send_packet(cli->fd, MSG_RES_INFO, "[系統確認] 您已成功交出混淆詞語牌：「%s」！", p->chosen_word);
            }
            broadcast_room_packet(room, cli->fd, MSG_RES_INFO,
                "[進度通知] 玩家【%s】已交出混淆詞語牌！", p->nickname);

            if (check_all_others_submitted(room)) {
                transition_to_voting(room);
            }
            return;
        }

        case MSG_REQ_VOTE: {
            if (!room || cur_state != STATE_VOTING ||
                p_idx == room->storyteller_idx || !room->players[p_idx].dialog_granted) {
                send_packet(cli->fd, MSG_RES_ERROR,
                    "108|[Dialog Control 拒絕] 目前未輪到您投票，Server 忽略此行動！");
                return;
            }
            RoomPlayer *p = &room->players[p_idx];
            int v_idx = atoi(params);
            if (v_idx < 1 || v_idx > room->pool_count) {
                send_packet(cli->fd, MSG_RES_ERROR, "108|投票編號超出範圍 (1~%d)", room->pool_count);
                return;
            }
            if (strcmp(room->pool[v_idx - 1].owner_nick, p->nickname) == 0) {
                send_packet(cli->fd, MSG_RES_ERROR,
                    "108|[Server 裁判規則攔截] 禁止投給自己交出的詞語牌（「%s」）！", p->chosen_word);
                return;
            }

            p->voted = true;
            p->vote_index = v_idx - 1;
            p->dialog_granted = false;

            if (room->is_gui_room) {
                send_packet(cli->fd, MSG_RES_INFO, "[系統確認] 您已成功投給第 (%d) 張圖片！", v_idx);
            } else {
                send_packet(cli->fd, MSG_RES_INFO,
                    "[系統確認] 您已成功投給 (%d) 「%s」！", v_idx, room->pool[v_idx - 1].word);
            }
            broadcast_room_packet(room, cli->fd, MSG_RES_INFO,
                "[進度通知] 玩家【%s】已完成投票！", p->nickname);

            if (check_all_others_voted(room)) {
                evaluate_round_scores(room);
            }
            return;
        }

        case MSG_REQ_SAVE: {
            if (!room) {
                send_packet(cli->fd, MSG_RES_ERROR, "109|請先加入房間才能保存對局狀態");
                return;
            }
            char path[128];
            if (save_room_to_file(room, path, sizeof(path))) {
                broadcast_room_packet(room, -1, MSG_RES_INFO,
                    "💾 [對局狀態保存] 玩家【%s】已將房間【%s】的未完成對局進度保存至 `%s`！",
                    cli->nickname, room->room_id, path);
            } else {
                send_packet(cli->fd, MSG_RES_ERROR, "109|寫入存檔失敗");
            }
            return;
        }

        case MSG_REQ_LOAD: {
            if (!room || p_idx < 0) {
                send_packet(cli->fd, MSG_RES_ERROR, "110|請先加入房間才能載入對局進度");
                return;
            }
            if (cur_state == STATE_ROUND_WAIT) {
                send_packet(cli->fd, MSG_RES_ERROR, "110|回合結算等待階段（5 秒），暫時禁止載入對局進度");
                return;
            }
            if (room->players[p_idx].player_number != 1) {
                send_packet(cli->fd, MSG_RES_ERROR, "110|權限不足：僅限房主 (Player 1) 可以載入對局進度");
                return;
            }
            const char *target_id = (strlen(params) > 0) ? params : room->room_id;
            if (is_gui_room_name(target_id) != room->is_gui_room) {
                send_packet(cli->fd, MSG_RES_ERROR,
                    "110|模式不符：GUI 房間只能讀取 GUI 存檔，普通房間只能讀取普通存檔");
                return;
            }
            char target_path[128];
            snprintf(target_path, sizeof(target_path), "saves/room_%s.sav", target_id);
            struct stat st_buf;
            if (stat(target_path, &st_buf) != 0) {
                send_packet(cli->fd, MSG_RES_ERROR, "110|找不到存檔 %s", target_path);
                return;
            }

            if ((cur_state == STATE_STORYTELLER_TURN ||
                 cur_state == STATE_OTHERS_SUBMIT ||
                 cur_state == STATE_VOTING) &&
                strcmp(target_id, room->room_id) != 0) {
                char save_path[128];
                if (save_room_to_file(room, save_path, sizeof(save_path))) {
                    broadcast_room_packet(room, -1, MSG_RES_INFO,
                        "💾 [讀檔前自動存檔] 已將目前對局進度保存至 `%s`！", save_path);
                }
            }

            if (load_room_from_file(room, target_id)) {
                broadcast_room_packet(room, -1, MSG_RES_INFO,
                    "📂 [對局狀態恢復] 已成功載入房間【%s】的存檔進度（恢復至第 %d 回合）！",
                    target_id, room->round_num);
                if (count_online_in_room(room) >= MIN_PLAYERS_TO_PLAY) {
                    start_round(room);
                }
            } else {
                send_packet(cli->fd, MSG_RES_ERROR, "110|找不到存檔 saves/room_%s.sav", target_id);
            }
            return;
        }

        case MSG_REQ_CHAT: {
            if (!room) {
                send_packet(cli->fd, MSG_RES_ERROR, "111|請先加入房間再發送房間聊天訊息");
                return;
            }
            if (strlen(params) == 0) {
                send_packet(cli->fd, MSG_RES_ERROR, "111|聊天訊息不可為空白");
                return;
            }
            broadcast_room_packet(room, -1, MSG_RES_INFO,
                "💬 [%s] %s (Player %d): %s",
                room->room_id, cli->nickname, room->players[p_idx].player_number, params);
            return;
        }

        default:
            send_packet(cli->fd, MSG_RES_ERROR, "999|未知的協定訊息代碼 (%d)", msg_code);
            return;
    }
}

// 主程式：初始化 TCP Server、啟動計時 Thread 與 select() Event Loop
int main(int argc, char *argv[]) {
    srand((unsigned int)time(NULL));
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    int port = DEFAULT_PORT;
    if (argc >= 2) port = atoi(argv[1]);
    if (argc >= 3) g_round_timeout = atoi(argv[2]);

    if (!load_words_database("words.txt")) {
        fprintf(stderr, "[Fatal Error] 無法載入 words.txt 或詞語數量不足 500 個！\n");
        return EXIT_FAILURE;
    }
    load_frames_database();

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return EXIT_FAILURE;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port = htons((uint16_t)port);

    if (bind(listen_fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        perror("bind");
        close(listen_fd);
        return EXIT_FAILURE;
    }

    if (listen(listen_fd, 32) < 0) {
        perror("listen");
        close(listen_fd);
        return EXIT_FAILURE;
    }

    pthread_t tid;
    if (pthread_create(&tid, NULL, timer_watchdog_thread, NULL) != 0) {
        perror("pthread_create");
        close(listen_fd);
        return EXIT_FAILURE;
    }
    pthread_detach(tid);

    printf("============================================================\n");
    printf("  《妙語說書人 Dixit》Stateful GUI+CLI C Server 啟動成功\n");
    char server_ip[INET_ADDRSTRLEN];
    safe_copy(server_ip, sizeof(server_ip), "127.0.0.1");
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) == 0) {
        for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET) {
                char ip_buf[INET_ADDRSTRLEN];
                struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
                if (inet_ntop(AF_INET, &sa->sin_addr, ip_buf, sizeof(ip_buf)) &&
                    strncmp(ip_buf, "127.", 4) != 0) {
                    safe_copy(server_ip, sizeof(server_ip), ip_buf);
                    break;
                }
            }
        }
        freeifaddrs(ifaddr);
    }
    printf("  詞語牌庫：%d 個 | 海綿寶寶圖片牌庫：%d 張\n", g_total_words, g_total_frames);
    printf("  Server IP：%s | 監聽 Port：%d | 階段限時：%d 秒\n",
           server_ip, port, g_round_timeout);
    printf("============================================================\n");
    fflush(stdout);

    fd_set rset;
    while (g_server_running) {
        FD_ZERO(&rset);
        FD_SET(listen_fd, &rset);
        int max_fd = listen_fd;

        pthread_mutex_lock(&g_state_mutex);
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (g_clients[i].connected && g_clients[i].fd >= 0) {
                FD_SET(g_clients[i].fd, &rset);
                if (g_clients[i].fd > max_fd) max_fd = g_clients[i].fd;
            }
        }
        pthread_mutex_unlock(&g_state_mutex);

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int nready = select(max_fd + 1, &rset, NULL, NULL, &tv);
        if (nready < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        if (nready == 0) continue;

        if (FD_ISSET(listen_fd, &rset)) {
            struct sockaddr_in cli_addr;
            socklen_t cli_len = sizeof(cli_addr);
            int conn_fd = accept(listen_fd, (struct sockaddr *)&cli_addr, &cli_len);
            if (conn_fd >= 0) {
                pthread_mutex_lock(&g_state_mutex);
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; ++i) {
                    if (!g_clients[i].connected) {
                        slot = i;
                        break;
                    }
                }
                if (slot == -1) {
                    send_packet(conn_fd, MSG_RES_ERROR, "500|Server 連線人數已滿");
                    close(conn_fd);
                } else {
                    g_connect_seq++;
                    ClientConn *cc = &g_clients[slot];
                    memset(cc, 0, sizeof(ClientConn));
                    cc->connected = true;
                    cc->fd = conn_fd;
                    cc->global_order = g_connect_seq;
                    cc->room_idx = -1;
                    inet_ntop(AF_INET, &cli_addr.sin_addr, cc->ip_port, sizeof(cc->ip_port));
                    snprintf(cc->nickname, MAX_NICK_LEN, "Player%d", g_connect_seq);

                    printf("[Server] Client #%d connected from %s (fd=%d, default_nick=%s)\n",
                           cc->global_order, cc->ip_port, conn_fd, cc->nickname);
                    fflush(stdout);

                    send_packet(conn_fd, MSG_RES_WELCOME, "%d|%s", cc->global_order, cc->nickname);
                    send_packet(conn_fd, MSG_RES_STATE, "%d|0|0|None|%d", (int)STATE_LOBBY, g_round_timeout);
                }
                pthread_mutex_unlock(&g_state_mutex);
            }
        }

        pthread_mutex_lock(&g_state_mutex);
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (!g_clients[i].connected) continue;
            int fd = g_clients[i].fd;
            if (!FD_ISSET(fd, &rset)) continue;

            char buf[1024];
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) {
                printf("[Server] Client fd=%d (%s) disconnected.\n", fd, g_clients[i].nickname);
                fflush(stdout);
                remove_client_from_room_locked(i, true);
                close(fd);
                g_clients[i].connected = false;
            } else {
                buf[n] = '\0';
                if (g_clients[i].recv_len + n < (ssize_t)sizeof(g_clients[i].recv_buf) - 1) {
                    memcpy(g_clients[i].recv_buf + g_clients[i].recv_len, buf, (size_t)n + 1);
                    g_clients[i].recv_len += (int)n;
                }

                char *start = g_clients[i].recv_buf;
                char *newline = NULL;
                while ((newline = strchr(start, '\n')) != NULL) {
                    *newline = '\0';
                    if (strncmp(start, "113", 3) == 0) {
                        remove_client_from_room_locked(i, false);
                        close(fd);
                        g_clients[i].connected = false;
                        break;
                    }
                    handle_client_packet_locked(i, start);
                    start = newline + 1;
                }

                if (g_clients[i].connected) {
                    int rem_len = (int)strlen(start);
                    memmove(g_clients[i].recv_buf, start, (size_t)rem_len + 1);
                    g_clients[i].recv_len = rem_len;
                }
            }
        }
        pthread_mutex_unlock(&g_state_mutex);
    }

    close(listen_fd);
    return EXIT_SUCCESS;
}
