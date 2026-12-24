#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <gtk/gtk.h>

#include "protocol.h"

// 預設模式控制變數 (0: 普通指令模式 CLI, 1: GUI 視窗模式)
#define DEFAULT_GUI_MODE 0
static bool g_gui_mode = (DEFAULT_GUI_MODE != 0);

// Stateful Client 局部遊戲狀態結構 (Local Game State)
typedef struct {
    char nickname[MAX_NICK_LEN];
    int score;
} ScoreEntry;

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
    ScoreEntry scoreboard[MAX_PLAYERS_IN_ROOM];
    int scoreboard_count;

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
static int g_argc = 0;
static char **g_argv = NULL;

// GTK 3 GUI 介面元件指標與狀態
typedef struct {
    GtkWidget *window;
    GtkWidget *btn_nick;
    GtkWidget *btn_rooms;
    GtkWidget *btn_join;
    GtkWidget *btn_start;
    GtkWidget *btn_leave;
    GtkWidget *btn_save;
    GtkWidget *btn_load;
    GtkWidget *btn_surrender;
    GtkWidget *btn_to_cli;

    GtkWidget *lbl_status;
    GtkWidget *lbl_clue;
    GtkWidget *lbl_prompt;

    GtkWidget *pool_frame;
    GtkWidget *pool_grid;
    GtkWidget *hand_grid;
    GtkWidget *score_vbox;

    GtkWidget *log_view;
    GtkTextBuffer *log_buf;
    GtkWidget *chat_entry;
    GtkWidget *btn_chat;

    GtkWidget *active_modal_dlg;
    bool gtk_initialized;
    bool waiting_room_list;
} GuiWidgets;

typedef struct {
    pthread_t recv_tid;
    bool recv_thread_running;
    volatile sig_atomic_t recv_stop;
    char queue[64][MAX_LINE_LEN];
    int q_head;
    int q_tail;
    int q_count;
    bool disconnected;
    bool idle_scheduled;
} GuiNetBridge;

static GuiWidgets g_ui;
static GuiNetBridge g_net;
static pthread_mutex_t g_net_mutex = PTHREAD_MUTEX_INITIALIZER;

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

static bool is_gui_room_name(const char *name) {
    return (name != NULL && strncmp(name, "GUI_", 4) == 0);
}

static const char* display_room_name(const char *name) {
    if (is_gui_room_name(name)) return name + 4;
    return name;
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
           "  /gui                         : [大廳限定] 切換至 GTK 3 圖形介面 (海綿寶寶卡牌模式)\n"
           "  /nick <暱稱>                 : 設定或修改個人自訂暱稱 (MSG_REQ_NICK=101)\n"
           "  /rooms                       : 查詢目前普通模式房間列表 (MSG_REQ_ROOMS=102)\n"
           "  /join <房間名稱>             : 建立或加入指定普通遊戲房間 (MSG_REQ_JOIN=103)\n"
           "  /leave                       : [例外指令] 隨時離開房間返回大廳 (MSG_REQ_LEAVE=104)\n"
           "  /start                       : 在房間內開始對局，需 >=3 人 (MSG_REQ_START=105)\n"
           "  /story <手牌1-6> <一句描述>  : [說書人專用] 選牌並傳送描述 (MSG_REQ_STORY=106)\n"
           "  /pick <手牌1-6>              : [閒家專用] 選出混淆的詞語牌 (MSG_REQ_PICK=107)\n"
           "  /vote <編號1-N>              : [閒家專用] 投票猜測說書人的詞 (MSG_REQ_VOTE=108)\n"
           "  /save                        : 儲存未完成的對局進度 (MSG_REQ_SAVE=109)\n"
           "  /load [房間名稱]             : 讀取並恢復先前保存的對局，僅限房主使用 (MSG_REQ_LOAD=110)\n"
           "  /chat <訊息>                 : 在房間內發送即時聊天訊息 (MSG_REQ_CHAT=111)\n"
           "  /surrender                   : [例外指令] 未輪到行動時亦可隨時認輸 (MSG_REQ_SURRENDER=112)\n"
           "  /hand                        : [本地查詢] 直接顯示 Client 本地儲存之手牌與狀態\n"
           "  /state                       : [本地查詢] 檢視 Stateful Client 內部狀態機資訊\n"
           "  /quit (或按 Ctrl+D)          : 正常結束連線並退出程式 (MSG_REQ_QUIT=113)\n"
           "=====================================================================\n"
           ANSI_RESET);
    fflush(stdout);
}

// GUI 圖片與介面更新輔助函式
static bool resolve_frame_path(const char *filename, char *out_path, size_t out_sz) {
    if (!filename || strlen(filename) == 0) return false;
    snprintf(out_path, out_sz, "asset/spongebob_frames/%s", filename);
    if (access(out_path, R_OK) == 0) return true;
    snprintf(out_path, out_sz, "../spongebob_frames/%s", filename);
    if (access(out_path, R_OK) == 0) return true;
    return false;
}

static GtkWidget* create_card_image_widget(const char *filename, int w, int h) {
    char path[256];
    if (resolve_frame_path(filename, path, sizeof(path))) {
        GError *err = NULL;
        GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, w, h, TRUE, &err);
        if (pb) {
            GtkWidget *img = gtk_image_new_from_pixbuf(pb);
            g_object_unref(pb);
            return img;
        }
        if (err) g_error_free(err);
    }
    return gtk_label_new("[圖片載入失敗]");
}

static void gui_append_log(const char *text) {
    if (!g_gui_mode || !g_ui.log_buf || !g_ui.log_view) return;
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(g_ui.log_buf, &end);
    gtk_text_buffer_insert(g_ui.log_buf, &end, text, -1);
    gtk_text_buffer_insert(g_ui.log_buf, &end, "\n", 1);

    GtkTextMark *mark = gtk_text_buffer_get_insert(g_ui.log_buf);
    gtk_text_buffer_get_end_iter(g_ui.log_buf, &end);
    gtk_text_buffer_move_mark(g_ui.log_buf, mark, &end);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(g_ui.log_view), mark);
}

static void gui_show_nonmodal_alert(GtkMessageType mtype, const char *title, const char *msg) {
    if (!g_gui_mode || !g_ui.window) return;
    GtkWidget *dlg = gtk_message_dialog_new(
        GTK_WINDOW(g_ui.window),
        GTK_DIALOG_DESTROY_WITH_PARENT,
        mtype,
        GTK_BUTTONS_OK,
        "%s", msg);
    gtk_window_set_title(GTK_WINDOW(dlg), title);
    g_signal_connect(dlg, "response", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show_all(dlg);
}

static void clear_container_children(GtkWidget *container) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(container));
    for (GList *l = children; l != NULL; l = l->next) {
        gtk_widget_destroy(GTK_WIDGET(l->data));
    }
    g_list_free(children);
}

static void gui_open_image_preview(const char *filename, const char *title) {
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        title,
        GTK_WINDOW(g_ui.window),
        GTK_DIALOG_DESTROY_WITH_PARENT,
        "關閉", GTK_RESPONSE_CLOSE,
        NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *img = create_card_image_widget(filename, 480, 360);
    gtk_box_pack_start(GTK_BOX(box), img, TRUE, TRUE, 6);
    g_signal_connect(dlg, "response", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show_all(dlg);
}

static void on_hand_card_clicked(GtkWidget *widget, gpointer data) {
    (void)widget;
    int idx = GPOINTER_TO_INT(data);
    if (idx < 1 || idx > g_cli.hand_count) return;
    const char *word = g_cli.hand[idx - 1];

    if (g_cli.state == STATE_STORYTELLER_TURN && g_cli.is_storyteller &&
        g_cli.dialog_authorized && g_cli.expected_req_type == MSG_REQ_STORY) {
        GtkWidget *dlg = gtk_dialog_new_with_buttons(
            "說書人出題 - 輸入描述",
            GTK_WINDOW(g_ui.window),
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            "取消", GTK_RESPONSE_CANCEL,
            "確認送出", GTK_RESPONSE_OK,
            NULL);
        gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);

        GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
        gtk_container_set_border_width(GTK_CONTAINER(box), 12);
        gtk_box_set_spacing(GTK_BOX(box), 8);

        GtkWidget *img = create_card_image_widget(word, 360, 270);
        char cap[128];
        snprintf(cap, sizeof(cap), "已選擇第 %d 張海綿寶寶手牌，請輸入給大家的描述：", idx);
        GtkWidget *lbl = gtk_label_new(cap);
        GtkWidget *entry = gtk_entry_new();
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "輸入一句創意描述...");
        gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);

        gtk_box_pack_start(GTK_BOX(box), img, TRUE, TRUE, 4);
        gtk_box_pack_start(GTK_BOX(box), lbl, FALSE, FALSE, 2);
        gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 4);
        gtk_widget_show_all(dlg);

        g_ui.active_modal_dlg = dlg;
        gint res = gtk_dialog_run(GTK_DIALOG(dlg));
        g_ui.active_modal_dlg = NULL;

        if (res == GTK_RESPONSE_OK) {
            const char *txt = gtk_entry_get_text(GTK_ENTRY(entry));
            char clue[MAX_CLUE_LEN];
            safe_copy(clue, sizeof(clue), txt);
            trim_str(clue);
            if (strlen(clue) == 0) {
                gui_show_nonmodal_alert(GTK_MESSAGE_WARNING, "描述不可空白", "說書人描述不可為空白！");
            } else if (g_cli.state == STATE_STORYTELLER_TURN && g_cli.dialog_authorized &&
                       g_cli.expected_req_type == MSG_REQ_STORY) {
                char payload[MAX_LINE_LEN];
                snprintf(payload, sizeof(payload), "%d|%s", idx, clue);
                g_cli.dialog_authorized = false;
                send_request(MSG_REQ_STORY, payload);
            }
        }
        gtk_widget_destroy(dlg);
        return;
    }

    if (g_cli.state == STATE_OTHERS_SUBMIT && !g_cli.is_storyteller &&
        g_cli.dialog_authorized && g_cli.expected_req_type == MSG_REQ_PICK) {
        GtkWidget *dlg = gtk_dialog_new_with_buttons(
            "確認交出混淆牌",
            GTK_WINDOW(g_ui.window),
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            "取消", GTK_RESPONSE_CANCEL,
            "確認交出這張牌", GTK_RESPONSE_OK,
            NULL);
        gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);

        GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
        gtk_container_set_border_width(GTK_CONTAINER(box), 12);
        gtk_box_set_spacing(GTK_BOX(box), 8);

        GtkWidget *img = create_card_image_widget(word, 360, 270);
        char cap[128];
        snprintf(cap, sizeof(cap), "確定要交出第 %d 張海綿寶寶手牌作為混淆牌嗎？", idx);
        GtkWidget *lbl = gtk_label_new(cap);
        gtk_box_pack_start(GTK_BOX(box), img, TRUE, TRUE, 4);
        gtk_box_pack_start(GTK_BOX(box), lbl, FALSE, FALSE, 4);
        gtk_widget_show_all(dlg);

        g_ui.active_modal_dlg = dlg;
        gint res = gtk_dialog_run(GTK_DIALOG(dlg));
        g_ui.active_modal_dlg = NULL;

        if (res == GTK_RESPONSE_OK && g_cli.state == STATE_OTHERS_SUBMIT &&
            g_cli.dialog_authorized && g_cli.expected_req_type == MSG_REQ_PICK) {
            char payload[32];
            snprintf(payload, sizeof(payload), "%d", idx);
            g_cli.dialog_authorized = false;
            send_request(MSG_REQ_PICK, payload);
        }
        gtk_widget_destroy(dlg);
        return;
    }

    gui_open_image_preview(word, "手牌圖片預覽");
}

static void on_pool_card_clicked(GtkWidget *widget, gpointer data) {
    (void)widget;
    int v_idx = GPOINTER_TO_INT(data);
    if (v_idx < 1 || v_idx > g_cli.pool_count) return;
    if (v_idx == g_cli.self_pool_idx) {
        gui_show_nonmodal_alert(GTK_MESSAGE_WARNING, "規則攔截", "這是您自己交出的牌，不可投給自己！");
        return;
    }
    const char *word = g_cli.pool[v_idx - 1];

    if (g_cli.state != STATE_VOTING || g_cli.is_storyteller ||
        !g_cli.dialog_authorized || g_cli.expected_req_type != MSG_REQ_VOTE) {
        gui_open_image_preview(word, "場上圖片預覽");
        return;
    }

    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "確認投票",
        GTK_WINDOW(g_ui.window),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "取消", GTK_RESPONSE_CANCEL,
        "確定投給這張", GTK_RESPONSE_OK,
        NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);

    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 8);

    GtkWidget *img = create_card_image_widget(word, 360, 270);
    char cap[128];
    snprintf(cap, sizeof(cap), "確定要投票給第 (%d) 張圖片嗎？", v_idx);
    GtkWidget *lbl = gtk_label_new(cap);
    gtk_box_pack_start(GTK_BOX(box), img, TRUE, TRUE, 4);
    gtk_box_pack_start(GTK_BOX(box), lbl, FALSE, FALSE, 4);
    gtk_widget_show_all(dlg);

    g_ui.active_modal_dlg = dlg;
    gint res = gtk_dialog_run(GTK_DIALOG(dlg));
    g_ui.active_modal_dlg = NULL;

    if (res == GTK_RESPONSE_OK && g_cli.state == STATE_VOTING &&
        g_cli.dialog_authorized && g_cli.expected_req_type == MSG_REQ_VOTE) {
        char payload[32];
        snprintf(payload, sizeof(payload), "%d", v_idx);
        g_cli.dialog_authorized = false;
        send_request(MSG_REQ_VOTE, payload);
    }
    gtk_widget_destroy(dlg);
}

static void gui_refresh_pool(void) {
    if (!g_gui_mode || !g_ui.pool_grid || !g_ui.pool_frame) return;
    clear_container_children(g_ui.pool_grid);

    bool show_pool = ((g_cli.state == STATE_VOTING || g_cli.state == STATE_ROUND_WAIT) &&
                      g_cli.pool_count > 0);
    if (!show_pool) {
        gtk_widget_hide(g_ui.pool_frame);
        return;
    }

    for (int i = 0; i < g_cli.pool_count; ++i) {
        GtkWidget *btn = gtk_button_new();
        GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        GtkWidget *img = create_card_image_widget(g_cli.pool[i], 200, 150);

        char cap[96];
        bool is_self = ((i + 1) == g_cli.self_pool_idx);
        if (is_self) {
            snprintf(cap, sizeof(cap), "(%d) 自己的牌 (不可投)", i + 1);
            gtk_widget_set_sensitive(btn, FALSE);
        } else {
            snprintf(cap, sizeof(cap), "(%d) 點擊投票", i + 1);
        }
        GtkWidget *lbl = gtk_label_new(cap);
        gtk_box_pack_start(GTK_BOX(vbox), img, TRUE, TRUE, 2);
        gtk_box_pack_start(GTK_BOX(vbox), lbl, FALSE, FALSE, 2);
        gtk_container_add(GTK_CONTAINER(btn), vbox);
        g_signal_connect(btn, "clicked", G_CALLBACK(on_pool_card_clicked), GINT_TO_POINTER(i + 1));

        gtk_grid_attach(GTK_GRID(g_ui.pool_grid), btn, i % 3, i / 3, 1, 1);
    }
    gtk_widget_show_all(g_ui.pool_frame);
}

static void gui_refresh_hand(void) {
    if (!g_gui_mode || !g_ui.hand_grid) return;
    clear_container_children(g_ui.hand_grid);

    if (g_cli.hand_count == 0) {
        GtkWidget *lbl = gtk_label_new("(目前尚無手牌，加入房間並開始遊戲後將發放海綿寶寶手牌)");
        gtk_grid_attach(GTK_GRID(g_ui.hand_grid), lbl, 0, 0, 3, 1);
        gtk_widget_show_all(g_ui.hand_grid);
        return;
    }

    for (int i = 0; i < g_cli.hand_count; ++i) {
        GtkWidget *btn = gtk_button_new();
        GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        GtkWidget *img = create_card_image_widget(g_cli.hand[i], 200, 150);

        char cap[64];
        if (g_cli.dialog_authorized && g_cli.expected_req_type == MSG_REQ_STORY) {
            snprintf(cap, sizeof(cap), "[%d] 點擊出題", i + 1);
        } else if (g_cli.dialog_authorized && g_cli.expected_req_type == MSG_REQ_PICK) {
            snprintf(cap, sizeof(cap), "[%d] 點擊交牌", i + 1);
        } else {
            snprintf(cap, sizeof(cap), "手牌 [%d]", i + 1);
        }
        GtkWidget *lbl = gtk_label_new(cap);
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(vbox), img, TRUE, TRUE, 2);
        gtk_box_pack_start(GTK_BOX(vbox), lbl, FALSE, FALSE, 2);
        gtk_container_add(GTK_CONTAINER(btn), vbox);
        g_signal_connect(btn, "clicked", G_CALLBACK(on_hand_card_clicked), GINT_TO_POINTER(i + 1));

        gtk_grid_attach(GTK_GRID(g_ui.hand_grid), btn, i % 3, i / 3, 1, 1);
    }
    gtk_widget_show_all(g_ui.hand_grid);
}

static void gui_refresh_status(void) {
    if (!g_gui_mode || !g_ui.window) return;

    char status_buf[1536];
    const char *rname = (strlen(g_cli.room_id) > 0) ? display_room_name(g_cli.room_id) : "大廳 (未入房)";
    snprintf(status_buf, sizeof(status_buf),
             "玩家: %s  |  房間: %s (Player %d)  |  回合: %d  |  得分: %d / %d  |  狀態: %s",
             g_cli.nickname, rname, g_cli.player_number, g_cli.round_num,
             g_cli.score, WINNING_SCORE, state_to_str(g_cli.state));
    gtk_label_set_text(GTK_LABEL(g_ui.lbl_status), status_buf);

    if (strlen(g_cli.current_clue) > 0 &&
        (g_cli.state == STATE_OTHERS_SUBMIT || g_cli.state == STATE_VOTING || g_cli.state == STATE_ROUND_WAIT)) {
        char clue_buf[512];
        snprintf(clue_buf, sizeof(clue_buf), "📢 說書人【%s】的描述：「%s」",
                 g_cli.storyteller_nick, g_cli.current_clue);
        gtk_label_set_text(GTK_LABEL(g_ui.lbl_clue), clue_buf);
        gtk_widget_show(g_ui.lbl_clue);
    } else {
        gtk_label_set_text(GTK_LABEL(g_ui.lbl_clue), "");
        gtk_widget_hide(g_ui.lbl_clue);
    }

    bool in_lobby = (g_cli.state == STATE_LOBBY);
    bool round_wait = (g_cli.state == STATE_ROUND_WAIT);
    bool in_active_game = (g_cli.state == STATE_STORYTELLER_TURN ||
                           g_cli.state == STATE_OTHERS_SUBMIT ||
                           g_cli.state == STATE_VOTING ||
                           g_cli.state == STATE_ROUND_WAIT);

    gtk_widget_set_sensitive(g_ui.btn_nick, !round_wait);
    gtk_widget_set_sensitive(g_ui.btn_rooms, !round_wait);
    gtk_widget_set_sensitive(g_ui.btn_join, in_lobby);
    gtk_widget_set_sensitive(g_ui.btn_start, g_cli.state == STATE_WAITING || g_cli.state == STATE_GAME_OVER);
    gtk_widget_set_sensitive(g_ui.btn_leave, !in_lobby);
    gtk_widget_set_sensitive(g_ui.btn_save, !in_lobby);
    gtk_widget_set_sensitive(g_ui.btn_load, !in_lobby && !round_wait && g_cli.player_number == 1);
    gtk_widget_set_sensitive(g_ui.btn_surrender, in_active_game);
    gtk_widget_set_sensitive(g_ui.btn_to_cli, in_lobby);
    gtk_widget_set_sensitive(g_ui.chat_entry, !in_lobby);
    gtk_widget_set_sensitive(g_ui.btn_chat, !in_lobby);
}

static void gui_refresh_scoreboard(void) {
    if (!g_gui_mode || !g_ui.score_vbox) return;
    clear_container_children(g_ui.score_vbox);

    int my_score = g_cli.score;
    for (int i = 0; i < g_cli.scoreboard_count; ++i) {
        if (strcmp(g_cli.scoreboard[i].nickname, g_cli.nickname) == 0) {
            my_score = g_cli.scoreboard[i].score;
            break;
        }
    }

    GtkWidget *my_frame = gtk_frame_new(NULL);
    GtkWidget *my_lbl = gtk_label_new(NULL);
    gchar *esc_me = g_markup_escape_text(strlen(g_cli.nickname) > 0 ? g_cli.nickname : "我", -1);
    gchar *my_markup = g_strdup_printf(
        "<span weight=\"bold\" foreground=\"#1E6BD6\">★ 【我】%s\n   總分：%d / %d 分</span>",
        esc_me, my_score, WINNING_SCORE);
    gtk_label_set_markup(GTK_LABEL(my_lbl), my_markup);
    gtk_label_set_xalign(GTK_LABEL(my_lbl), 0.0f);
    gtk_widget_set_margin_start(my_lbl, 8);
    gtk_widget_set_margin_end(my_lbl, 8);
    gtk_widget_set_margin_top(my_lbl, 6);
    gtk_widget_set_margin_bottom(my_lbl, 6);
    gtk_container_add(GTK_CONTAINER(my_frame), my_lbl);
    gtk_box_pack_start(GTK_BOX(g_ui.score_vbox), my_frame, FALSE, FALSE, 4);
    g_free(esc_me);
    g_free(my_markup);

    gtk_box_pack_start(GTK_BOX(g_ui.score_vbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);

    ScoreEntry others[MAX_PLAYERS_IN_ROOM];
    int other_cnt = 0;
    for (int i = 0; i < g_cli.scoreboard_count; ++i) {
        if (strcmp(g_cli.scoreboard[i].nickname, g_cli.nickname) == 0) continue;
        others[other_cnt++] = g_cli.scoreboard[i];
    }
    for (int i = 0; i < other_cnt - 1; ++i) {
        for (int j = i + 1; j < other_cnt; ++j) {
            if (others[j].score > others[i].score) {
                ScoreEntry tmp = others[i];
                others[i] = others[j];
                others[j] = tmp;
            }
        }
    }

    if (other_cnt == 0) {
        GtkWidget *empty = gtk_label_new("(尚無其他玩家)");
        gtk_label_set_xalign(GTK_LABEL(empty), 0.0f);
        gtk_box_pack_start(GTK_BOX(g_ui.score_vbox), empty, FALSE, FALSE, 2);
    } else {
        for (int i = 0; i < other_cnt; ++i) {
            bool is_st = (g_cli.state != STATE_LOBBY && g_cli.state != STATE_WAITING &&
                          strcmp(others[i].nickname, g_cli.storyteller_nick) == 0);
            char row_txt[256];
            snprintf(row_txt, sizeof(row_txt), "%s%s：%d 分",
                     is_st ? "📖 " : "  ", others[i].nickname, others[i].score);
            GtkWidget *lbl = gtk_label_new(row_txt);
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            gtk_box_pack_start(GTK_BOX(g_ui.score_vbox), lbl, FALSE, FALSE, 3);
        }
    }
    gtk_widget_show_all(g_ui.score_vbox);
}

static void on_room_list_join_clicked(GtkWidget *btn, gpointer dlg_ptr) {
    const char *rid = (const char *)g_object_get_data(G_OBJECT(btn), "room_id");
    if (rid && g_cli.state == STATE_LOBBY) {
        send_request(MSG_REQ_JOIN, rid);
    }
    gtk_widget_destroy(GTK_WIDGET(dlg_ptr));
}

static void gui_show_room_list_dialog_clean(const char *payload) {
    if (!g_gui_mode || !g_ui.window) return;

    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "房間列表",
        GTK_WINDOW(g_ui.window),
        GTK_DIALOG_DESTROY_WITH_PARENT,
        "關閉", GTK_RESPONSE_CLOSE,
        NULL);
    gtk_window_set_default_size(GTK_WINDOW(dlg), 540, 320);

    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 6);

    char copy[MAX_LINE_LEN];
    safe_copy(copy, sizeof(copy), payload);

    int gui_count = 0;
    char *saveptr = NULL;
    char *line = strtok_r(copy, "\n", &saveptr);
    while (line) {
        char *tag = strstr(line, "[GUI] 房間【");
        if (tag) {
            char *name_start = tag + strlen("[GUI] 房間【");
            char *name_end = strstr(name_start, "】");
            if (name_end) {
                size_t nlen = (size_t)(name_end - name_start);
                char full_room[MAX_ROOM_LEN] = {0};
                if (nlen >= sizeof(full_room)) nlen = sizeof(full_room) - 1;
                memcpy(full_room, name_start, nlen);
                full_room[nlen] = '\0';

                GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
                char display_line[256];
                snprintf(display_line, sizeof(display_line), "房間【%s】%s",
                         display_room_name(full_room), name_end + strlen("】"));
                GtkWidget *lbl = gtk_label_new(display_line);
                gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
                gtk_box_pack_start(GTK_BOX(row), lbl, TRUE, TRUE, 4);

                if (g_cli.state == STATE_LOBBY) {
                    GtkWidget *jbtn = gtk_button_new_with_label("加入");
                    g_object_set_data_full(G_OBJECT(jbtn), "room_id", g_strdup(full_room), g_free);
                    g_signal_connect(jbtn, "clicked", G_CALLBACK(on_room_list_join_clicked), dlg);
                    gtk_box_pack_end(GTK_BOX(row), jbtn, FALSE, FALSE, 4);
                }
                gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 2);
                gui_count++;
            }
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }

    if (gui_count == 0) {
        GtkWidget *empty_lbl = gtk_label_new("目前沒有任何房間，請點擊「建立/加入房間」來開新房間！");
        gtk_box_pack_start(GTK_BOX(box), empty_lbl, FALSE, FALSE, 12);
    }

    g_signal_connect(dlg, "response", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show_all(dlg);
}

// 處理來自 Server 的協定回應 (CLI 與 GUI 共用核心狀態機)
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
            if (g_gui_mode) {
                char msg[256];
                snprintf(msg, sizeof(msg), "歡迎連上《妙語說書人》！您是第 %d 位玩家，暱稱：【%s】",
                         g_cli.global_order, g_cli.nickname);
                gui_append_log(msg);
                gui_refresh_status();
                gui_refresh_scoreboard();
            } else {
                printf(ANSI_GREEN "\n************************************************************\n"
                       "  歡迎連上《妙語說書人 Dixit》伺服器！\n"
                       "  您是第 %d 位連上 Server 的使用者，目前暱稱為：【%s】\n"
                       "  輸入 /help 查看指令，/join <房名> 加入普通房間，或 /gui 切換至圖片 GUI 模式！\n"
                       "************************************************************\n" ANSI_RESET,
                       g_cli.global_order, g_cli.nickname);
            }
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
                if (g_gui_mode) {
                    char msg[1536];
                    snprintf(msg, sizeof(msg), "[加入房間成功] 房間【%s】(目前 %s 人) — %s",
                             display_room_name(g_cli.room_id), tot_s, desc);
                    gui_append_log(msg);
                    gui_refresh_status();
                    gui_refresh_scoreboard();
                } else {
                    printf(ANSI_YELLOW "\n[加入房間成功] 您已進入房間【%s】(目前人數: %s 人)\n"
                           "  >>> 您的角色身分：%s <<<\n" ANSI_RESET,
                           g_cli.room_id, tot_s, desc);
                }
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
                    if (g_cli.state == STATE_LOBBY) {
                        g_cli.room_id[0] = '\0';
                        g_cli.hand_count = 0;
                        g_cli.pool_count = 0;
                        g_cli.scoreboard_count = 0;
                        g_cli.score = 0;
                    }
                }
                if (g_gui_mode) {
                    if (g_ui.active_modal_dlg != NULL) {
                        gtk_dialog_response(GTK_DIALOG(g_ui.active_modal_dlg), GTK_RESPONSE_CANCEL);
                    }
                    if (g_cli.state != STATE_VOTING && g_cli.state != STATE_ROUND_WAIT) {
                        gtk_label_set_text(GTK_LABEL(g_ui.lbl_prompt), "請留意狀態與提示訊息...");
                    }
                    gui_refresh_status();
                    gui_refresh_scoreboard();
                    gui_refresh_hand();
                    gui_refresh_pool();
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
                if (g_gui_mode) {
                    gui_refresh_status();
                    gui_refresh_scoreboard();
                    gui_refresh_hand();
                } else {
                    display_local_hand();
                }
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
                if (g_gui_mode) {
                    const char *gui_hint = prompt;
                    if (g_cli.expected_req_type == MSG_REQ_STORY) {
                        gui_hint = "🔔 輪到您擔任說書人！請直接點擊下方一張海綿寶寶手牌並輸入描述。";
                    } else if (g_cli.expected_req_type == MSG_REQ_PICK) {
                        gui_hint = "🔔 輪到您行動！請直接點擊下方一張海綿寶寶手牌作為混淆牌。";
                    } else if (g_cli.expected_req_type == MSG_REQ_VOTE) {
                        gui_hint = "🔔 輪到您投票！請直接點擊上方「投票區」的一張圖片牌。";
                    }
                    gtk_label_set_text(GTK_LABEL(g_ui.lbl_prompt), gui_hint);
                    gui_append_log(gui_hint);
                    gui_refresh_hand();
                    gui_refresh_pool();
                } else {
                    printf(ANSI_MAGENTA "\n🔔 [Dialog Control 行動通知] %s\n" ANSI_RESET, prompt);
                }
            }
            break;
        }

        case MSG_RES_CLUE: {
            char *sep = strchr(payload, '|');
            if (sep) {
                *sep = '\0';
                safe_copy(g_cli.storyteller_nick, MAX_NICK_LEN, payload);
                safe_copy(g_cli.current_clue, MAX_CLUE_LEN, sep + 1);
                if (g_gui_mode) {
                    char msg[512];
                    snprintf(msg, sizeof(msg), "📢 說書人【%s】給出的描述：「%s」",
                             g_cli.storyteller_nick, g_cli.current_clue);
                    gui_append_log(msg);
                    gui_refresh_status();
                    gui_refresh_scoreboard();
                } else {
                    printf(ANSI_YELLOW "\n--------------------------------------------------------\n"
                           "📢 [公布說書人描述] 說書人【%s】給出的描述是：\n"
                           "   >>> 「 %s 」 <<<\n"
                           "--------------------------------------------------------\n" ANSI_RESET,
                           payload, sep + 1);
                }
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
                if (!g_gui_mode) {
                    printf(ANSI_CYAN "\n========================================================\n"
                           "🎲 [公布打亂順序後的詞語牌] 請準備猜測哪張是說書人的牌：\n" ANSI_RESET);
                    if (strlen(g_cli.current_clue) > 0) {
                        printf(ANSI_YELLOW "📢 說書人【%s】的描述：「%s」\n" ANSI_RESET,
                               g_cli.storyteller_nick, g_cli.current_clue);
                    }
                }
                for (int i = 0; i < cnt && i < MAX_PLAYERS_IN_ROOM; ++i) {
                    char *w = strtok_r(NULL, "|", &saveptr);
                    if (w) {
                        safe_copy(g_cli.pool[g_cli.pool_count++], MAX_WORD_LEN, w);
                        if (!g_gui_mode) {
                            if (i + 1 == g_cli.self_pool_idx) {
                                printf("  (%d) %s " ANSI_RED "(← 您自己出的牌，不可投給此項)" ANSI_RESET "\n", i + 1, w);
                            } else {
                                printf("  (%d) %s\n", i + 1, w);
                            }
                        }
                    }
                }
                if (g_gui_mode) {
                    gui_append_log("🎲 場上所有玩家的牌已打亂公布於上方投票區！");
                    gui_refresh_pool();
                } else {
                    printf(ANSI_CYAN "========================================================\n" ANSI_RESET);
                }
            }
            break;
        }

        case MSG_RES_RESULT: {
            if (g_gui_mode) {
                gui_append_log(payload);
            } else {
                printf(ANSI_GREEN "%s\n" ANSI_RESET, payload);
            }
            break;
        }

        case MSG_RES_TIMER: {
            if (g_gui_mode) {
                char msg[128];
                snprintf(msg, sizeof(msg), "⏰ [倒數提醒] 本階段剩餘 %s 秒，請儘速操作！", payload);
                gui_append_log(msg);
            } else {
                printf(ANSI_RED "⏰ [回合倒數提醒] 本階段剩餘 %s 秒，請尚未行動的玩家儘速操作！\n" ANSI_RESET, payload);
            }
            break;
        }

        case MSG_RES_INFO: {
            if (strncmp(payload, "[SCOREBOARD]|", 13) == 0 || strcmp(payload, "[SCOREBOARD]") == 0) {
                char copy[MAX_LINE_LEN];
                safe_copy(copy, sizeof(copy), payload);
                g_cli.scoreboard_count = 0;
                char *saveptr = NULL;
                char *tok = strtok_r(copy, "|", &saveptr);
                while ((tok = strtok_r(NULL, "|", &saveptr)) != NULL &&
                       g_cli.scoreboard_count < MAX_PLAYERS_IN_ROOM) {
                    char *colon = strrchr(tok, ':');
                    if (colon) {
                        *colon = '\0';
                        safe_copy(g_cli.scoreboard[g_cli.scoreboard_count].nickname, MAX_NICK_LEN, tok);
                        g_cli.scoreboard[g_cli.scoreboard_count].score = atoi(colon + 1);
                        if (strcmp(g_cli.scoreboard[g_cli.scoreboard_count].nickname, g_cli.nickname) == 0) {
                            g_cli.score = g_cli.scoreboard[g_cli.scoreboard_count].score;
                        }
                        g_cli.scoreboard_count++;
                    }
                }
                if (g_gui_mode) {
                    gui_refresh_status();
                    gui_refresh_scoreboard();
                }
            } else if (strstr(payload, "[Server 多房間並行列表]") != NULL) {
                if (g_gui_mode) {
                    if (g_ui.waiting_room_list) {
                        g_ui.waiting_room_list = false;
                        gui_show_room_list_dialog_clean(payload);
                    } else {
                        gui_append_log(payload);
                    }
                } else {
                    printf("\n---------------- [普通模式房間列表] ----------------\n");
                    char copy[MAX_LINE_LEN];
                    safe_copy(copy, sizeof(copy), payload);
                    int cli_cnt = 0;
                    char *saveptr = NULL;
                    char *ln = strtok_r(copy, "\n", &saveptr);
                    while (ln) {
                        if (strstr(ln, "[CLI]") != NULL) {
                            printf("%s\n", ln);
                            cli_cnt++;
                        }
                        ln = strtok_r(NULL, "\n", &saveptr);
                    }
                    if (cli_cnt == 0) {
                        printf("  (目前沒有普通模式房間)\n");
                    }
                    printf("----------------------------------------------------\n");
                }
            } else {
                if (g_gui_mode) {
                    gui_append_log(payload);
                    if (strstr(payload, "[對話控制等待]") != NULL) {
                        gtk_label_set_text(GTK_LABEL(g_ui.lbl_prompt), payload);
                    }
                } else {
                    printf("%s\n", payload);
                }
            }
            break;
        }

        case MSG_RES_ERROR: {
            char *sep = strchr(payload, '|');
            if (g_gui_mode) {
                char msg[512];
                if (sep) {
                    *sep = '\0';
                    snprintf(msg, sizeof(msg), "❌ [錯誤 (Code %s)] %s", payload, sep + 1);
                } else {
                    snprintf(msg, sizeof(msg), "❌ [錯誤] %s", payload);
                }
                gui_append_log(msg);
                gui_show_nonmodal_alert(GTK_MESSAGE_ERROR, "錯誤通知", msg);
            } else {
                if (sep) {
                    *sep = '\0';
                    printf(ANSI_RED "❌ [錯誤/規則拒絕 (Code %s)] %s\n" ANSI_RESET, payload, sep + 1);
                } else {
                    printf(ANSI_RED "❌ [錯誤] %s\n" ANSI_RESET, payload);
                }
            }
            break;
        }

        case MSG_RES_GAMEOVER: {
            char *sep = strchr(payload, '|');
            if (sep) {
                *sep = '\0';
                if (g_gui_mode) {
                    char msg[512];
                    snprintf(msg, sizeof(msg),
                             "🎉 【對局結束】恭喜玩家【%s】以 %s 分贏得本場勝利！\n可點擊「開始遊戲」開新局或「離開房間」返回大廳。",
                             payload, sep + 1);
                    gui_append_log(msg);
                    gui_show_nonmodal_alert(GTK_MESSAGE_INFO, "對局結束", msg);
                } else {
                    printf(ANSI_YELLOW "\n🎉🎉🎉====================================================🎉🎉🎉\n"
                           "  【對局結束】恭喜玩家【%s】以 %s 分贏得本場《妙語說書人》勝利！\n"
                           "  您可輸入 /start 重新開始新一局，或輸入 /leave 返回大廳。\n"
                           "🎉🎉🎉====================================================🎉🎉🎉\n" ANSI_RESET,
                           payload, sep + 1);
                }
            }
            break;
        }

        default:
            if (g_gui_mode) {
                gui_append_log(payload);
            } else {
                printf("[Server] %s\n", payload);
            }
            break;
    }
    if (!g_gui_mode) fflush(stdout);
}

// CLI 模式使用者輸入與本地規則檢查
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
        printf(ANSI_CYAN "[Stateful Client 本地狀態檢查] 模式: %s | 狀態: %s | 房間: %s | 順位: Player %d | "
               "說書人: %s | Dialog Control 授權: %s\n" ANSI_RESET,
               g_gui_mode ? "GUI" : "CLI",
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
    if (strcmp(line, "/gui") == 0) {
        if (g_cli.state != STATE_LOBBY) {
            printf(ANSI_RED "[Client 本地狀態檢查攔截] GUI 模式與普通模式不可在同一房間遊玩！請先輸入 /leave 返回大廳再輸入 /gui。\n" ANSI_RESET);
            fflush(stdout);
            return;
        }
        g_gui_mode = true;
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
        if (is_gui_room_name(rest)) {
            printf(ANSI_RED "[Client 模式隔離攔截] 普通模式不可加入 GUI 房間（GUI_ 開頭）！請先輸入 /gui 切換模式。\n" ANSI_RESET);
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
        if (strlen(rest) > 0 && is_gui_room_name(rest)) {
            printf(ANSI_RED "[Client 模式隔離攔截] 普通模式不可載入 GUI 房間存檔！\n" ANSI_RESET);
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

// CLI 模式主迴圈 (select 同時監聽 Socket 與 STDIN)
static void run_cli_mode(void) {
    fd_set rset;
    char recv_buf[MAX_LINE_LEN * 2];
    int recv_len = 0;
    bool stdin_open = true;

    printf(ANSI_CYAN "\n[模式通知] 目前為普通指令模式 (CLI)。在大廳輸入 /gui 可切換至海綿寶寶 GUI 模式。\n" ANSI_RESET);
    fflush(stdout);

    while (g_client_running && !g_gui_mode) {
        FD_ZERO(&rset);
        FD_SET(g_cli.sock_fd, &rset);
        int max_fd = g_cli.sock_fd;
        if (stdin_open) {
            FD_SET(STDIN_FILENO, &rset);
            if (STDIN_FILENO > max_fd) max_fd = STDIN_FILENO;
        }

        int nready = select(max_fd + 1, &rset, NULL, NULL, NULL);
        if (nready < 0) {
            if (errno == EINTR) continue;
            perror("select");
            g_client_running = 0;
            break;
        }

        if (FD_ISSET(g_cli.sock_fd, &rset)) {
            char buf[1024];
            ssize_t n = recv(g_cli.sock_fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) {
                printf(ANSI_RED "\n[連線中斷偵測] 與 Server 的連線已中斷，Client 安全退出。\n" ANSI_RESET);
                g_client_running = 0;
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
                g_client_running = 0;
                break;
            }
            handle_user_input(input_line);
        }
    }
}

// GTK 3 GUI 模式回呼與視窗建立
static void gui_prompt_input(const char *title, const char *label_txt, const char *placeholder,
                             char *out_buf, size_t out_sz, bool *out_ok) {
    *out_ok = false;
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        title,
        GTK_WINDOW(g_ui.window),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "取消", GTK_RESPONSE_CANCEL,
        "確定", GTK_RESPONSE_OK,
        NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);

    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 8);

    GtkWidget *lbl = gtk_label_new(label_txt);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);

    gtk_box_pack_start(GTK_BOX(box), lbl, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 4);
    gtk_widget_show_all(dlg);

    g_ui.active_modal_dlg = dlg;
    gint res = gtk_dialog_run(GTK_DIALOG(dlg));
    g_ui.active_modal_dlg = NULL;

    if (res == GTK_RESPONSE_OK) {
        safe_copy(out_buf, out_sz, gtk_entry_get_text(GTK_ENTRY(entry)));
        trim_str(out_buf);
        *out_ok = true;
    }
    gtk_widget_destroy(dlg);
}

static void on_btn_nick(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    char buf[MAX_NICK_LEN];
    bool ok = false;
    gui_prompt_input("更改暱稱", "請輸入新的玩家暱稱：", "輸入暱稱...", buf, sizeof(buf), &ok);
    if (ok && strlen(buf) > 0) {
        safe_copy(g_cli.nickname, MAX_NICK_LEN, buf);
        send_request(MSG_REQ_NICK, buf);
        gui_refresh_status();
        gui_refresh_scoreboard();
    }
}

static void on_btn_rooms(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    g_ui.waiting_room_list = true;
    send_request(MSG_REQ_ROOMS, "");
}

static void on_btn_join(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    if (g_cli.state != STATE_LOBBY) return;
    char buf[MAX_ROOM_LEN];
    bool ok = false;
    gui_prompt_input("建立或加入房間", "請輸入房間名稱：", "例如: room1", buf, sizeof(buf), &ok);
    if (ok && strlen(buf) > 0) {
        char gui_room[MAX_ROOM_LEN];
        if (is_gui_room_name(buf)) {
            safe_copy(gui_room, sizeof(gui_room), buf);
        } else {
            snprintf(gui_room, sizeof(gui_room), "GUI_%.*s", MAX_ROOM_LEN - 5, buf);
        }
        send_request(MSG_REQ_JOIN, gui_room);
    }
}

static void on_btn_start(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    send_request(MSG_REQ_START, "");
}

static void on_btn_leave(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    send_request(MSG_REQ_LEAVE, "");
}

static void on_btn_save(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    send_request(MSG_REQ_SAVE, "");
}

static void on_btn_load(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    char buf[MAX_ROOM_LEN];
    bool ok = false;
    gui_prompt_input("載入存檔 (僅限房主)", "輸入要載入的房間名稱 (留空則載入本房)：",
                     display_room_name(g_cli.room_id), buf, sizeof(buf), &ok);
    if (ok) {
        if (strlen(buf) == 0) {
            send_request(MSG_REQ_LOAD, "");
        } else if (is_gui_room_name(buf)) {
            send_request(MSG_REQ_LOAD, buf);
        } else {
            char gui_target[MAX_ROOM_LEN];
            snprintf(gui_target, sizeof(gui_target), "GUI_%.*s", MAX_ROOM_LEN - 5, buf);
            send_request(MSG_REQ_LOAD, gui_target);
        }
    }
}

static void on_btn_surrender(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    send_request(MSG_REQ_SURRENDER, "");
}

static void on_btn_to_cli(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    if (g_cli.state != STATE_LOBBY) {
        gui_show_nonmodal_alert(GTK_MESSAGE_WARNING, "無法切換", "請先離開房間再切換回指令模式！");
        return;
    }
    g_gui_mode = false;
    g_net.recv_stop = 1;
    if (g_ui.window) {
        gtk_widget_destroy(g_ui.window);
        g_ui.window = NULL;
    }
    gtk_main_quit();
}

static void on_chat_send(GtkWidget *w, gpointer d) {
    (void)w; (void)d;
    if (g_cli.state == STATE_LOBBY) return;
    const char *txt = gtk_entry_get_text(GTK_ENTRY(g_ui.chat_entry));
    char msg[MAX_LINE_LEN];
    safe_copy(msg, sizeof(msg), txt);
    trim_str(msg);
    if (strlen(msg) > 0) {
        send_request(MSG_REQ_CHAT, msg);
        gtk_entry_set_text(GTK_ENTRY(g_ui.chat_entry), "");
    }
}

static gboolean on_window_delete(GtkWidget *w, GdkEvent *e, gpointer d) {
    (void)w; (void)e; (void)d;
    send_request(MSG_REQ_QUIT, "");
    g_client_running = 0;
    g_net.recv_stop = 1;
    g_ui.window = NULL;
    gtk_main_quit();
    return FALSE;
}

static gboolean gui_drain_net_queue(gpointer data) {
    (void)data;
    while (1) {
        char line[MAX_LINE_LEN];
        bool has_line = false;
        bool disc = false;

        pthread_mutex_lock(&g_net_mutex);
        if (g_net.q_count > 0) {
            safe_copy(line, sizeof(line), g_net.queue[g_net.q_head]);
            g_net.q_head = (g_net.q_head + 1) % 64;
            g_net.q_count--;
            has_line = true;
        } else {
            disc = g_net.disconnected;
            g_net.idle_scheduled = false;
        }
        pthread_mutex_unlock(&g_net_mutex);

        if (has_line) {
            if (g_gui_mode && g_ui.window) {
                handle_server_response(line);
            }
            continue;
        }

        if (disc && g_gui_mode && g_ui.window) {
            gui_append_log("❌ 與 Server 的連線已中斷。");
            g_client_running = 0;
            g_net.recv_stop = 1;
            gtk_main_quit();
        }
        break;
    }
    return FALSE;
}

static void* gui_recv_thread_fn(void *arg) {
    (void)arg;
    char recv_buf[MAX_LINE_LEN * 2];
    int recv_len = 0;

    while (g_client_running && g_gui_mode && !g_net.recv_stop) {
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(g_cli.sock_fd, &rset);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 100000;

        int nready = select(g_cli.sock_fd + 1, &rset, NULL, NULL, &tv);
        if (nready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nready == 0) continue;

        if (FD_ISSET(g_cli.sock_fd, &rset)) {
            char buf[1024];
            ssize_t n = recv(g_cli.sock_fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) {
                pthread_mutex_lock(&g_net_mutex);
                g_net.disconnected = true;
                if (!g_net.idle_scheduled) {
                    g_net.idle_scheduled = true;
                    g_idle_add(gui_drain_net_queue, NULL);
                }
                pthread_mutex_unlock(&g_net_mutex);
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
                pthread_mutex_lock(&g_net_mutex);
                if (g_net.q_count < 64) {
                    safe_copy(g_net.queue[g_net.q_tail], MAX_LINE_LEN, start);
                    g_net.q_tail = (g_net.q_tail + 1) % 64;
                    g_net.q_count++;
                }
                if (!g_net.idle_scheduled) {
                    g_net.idle_scheduled = true;
                    g_idle_add(gui_drain_net_queue, NULL);
                }
                pthread_mutex_unlock(&g_net_mutex);
                start = nl + 1;
            }
            int rem = (int)strlen(start);
            memmove(recv_buf, start, (size_t)rem + 1);
            recv_len = rem;
        }
    }
    return NULL;
}

static void run_gtk_gui_mode(void) {
    if (!g_ui.gtk_initialized) {
        if (!gtk_init_check(&g_argc, &g_argv)) {
            fprintf(stderr, "[GUI Error] 無法初始化 GTK 視窗 (請確認 DISPLAY / WSLg 是否可用)，退回指令模式。\n");
            g_gui_mode = false;
            return;
        }
        g_ui.gtk_initialized = true;
    }

    g_ui.waiting_room_list = false;
    g_ui.active_modal_dlg = NULL;

    g_ui.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(g_ui.window), "妙語說書人 Dixit - 海綿寶寶圖片版");
    gtk_window_set_default_size(GTK_WINDOW(g_ui.window), 1180, 820);
    g_signal_connect(g_ui.window, "delete-event", G_CALLBACK(on_window_delete), NULL);

    GtkWidget *root_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(root_vbox), 8);
    gtk_container_add(GTK_CONTAINER(g_ui.window), root_vbox);

    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    g_ui.btn_nick = gtk_button_new_with_label("改暱稱");
    g_ui.btn_rooms = gtk_button_new_with_label("房間列表");
    g_ui.btn_join = gtk_button_new_with_label("建立/加入房間");
    g_ui.btn_start = gtk_button_new_with_label("開始遊戲");
    g_ui.btn_leave = gtk_button_new_with_label("離開房間");
    g_ui.btn_save = gtk_button_new_with_label("存檔");
    g_ui.btn_load = gtk_button_new_with_label("讀檔(房主)");
    g_ui.btn_surrender = gtk_button_new_with_label("認輸");
    g_ui.btn_to_cli = gtk_button_new_with_label("切換回指令模式");

    GtkWidget *btns[] = {
        g_ui.btn_nick, g_ui.btn_rooms, g_ui.btn_join, g_ui.btn_start,
        g_ui.btn_leave, g_ui.btn_save, g_ui.btn_load, g_ui.btn_surrender, g_ui.btn_to_cli
    };
    for (int i = 0; i < 9; ++i) {
        gtk_box_pack_start(GTK_BOX(toolbar), btns[i], FALSE, FALSE, 2);
    }
    g_signal_connect(g_ui.btn_nick, "clicked", G_CALLBACK(on_btn_nick), NULL);
    g_signal_connect(g_ui.btn_rooms, "clicked", G_CALLBACK(on_btn_rooms), NULL);
    g_signal_connect(g_ui.btn_join, "clicked", G_CALLBACK(on_btn_join), NULL);
    g_signal_connect(g_ui.btn_start, "clicked", G_CALLBACK(on_btn_start), NULL);
    g_signal_connect(g_ui.btn_leave, "clicked", G_CALLBACK(on_btn_leave), NULL);
    g_signal_connect(g_ui.btn_save, "clicked", G_CALLBACK(on_btn_save), NULL);
    g_signal_connect(g_ui.btn_load, "clicked", G_CALLBACK(on_btn_load), NULL);
    g_signal_connect(g_ui.btn_surrender, "clicked", G_CALLBACK(on_btn_surrender), NULL);
    g_signal_connect(g_ui.btn_to_cli, "clicked", G_CALLBACK(on_btn_to_cli), NULL);
    gtk_box_pack_start(GTK_BOX(root_vbox), toolbar, FALSE, FALSE, 2);

    g_ui.lbl_status = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(g_ui.lbl_status), 0.0f);
    g_ui.lbl_clue = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(g_ui.lbl_clue), 0.0f);
    g_ui.lbl_prompt = gtk_label_new("歡迎進入海綿寶寶圖片版！請點擊「房間列表」或「建立/加入房間」開始遊戲。");
    gtk_label_set_xalign(GTK_LABEL(g_ui.lbl_prompt), 0.0f);

    gtk_box_pack_start(GTK_BOX(root_vbox), g_ui.lbl_status, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(root_vbox), g_ui.lbl_clue, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(root_vbox), g_ui.lbl_prompt, FALSE, FALSE, 2);

    GtkWidget *cards_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(cards_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    GtkWidget *cards_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(cards_scroll), cards_vbox);

    g_ui.pool_frame = gtk_frame_new("場上投票區 (點擊圖片投票)");
    g_ui.pool_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g_ui.pool_grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(g_ui.pool_grid), 8);
    gtk_container_set_border_width(GTK_CONTAINER(g_ui.pool_grid), 6);
    gtk_container_add(GTK_CONTAINER(g_ui.pool_frame), g_ui.pool_grid);
    gtk_box_pack_start(GTK_BOX(cards_vbox), g_ui.pool_frame, FALSE, FALSE, 4);

    GtkWidget *hand_frame = gtk_frame_new("我的海綿寶寶手牌 (點擊出牌或放大預覽)");
    g_ui.hand_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g_ui.hand_grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(g_ui.hand_grid), 8);
    gtk_container_set_border_width(GTK_CONTAINER(g_ui.hand_grid), 6);
    gtk_container_add(GTK_CONTAINER(hand_frame), g_ui.hand_grid);
    gtk_box_pack_start(GTK_BOX(cards_vbox), hand_frame, TRUE, TRUE, 4);

    GtkWidget *main_hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(main_hbox), cards_scroll, TRUE, TRUE, 0);

    GtkWidget *score_frame = gtk_frame_new("🏆 玩家分數 (目標 30 分)");
    gtk_widget_set_size_request(score_frame, 240, -1);
    g_ui.score_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(g_ui.score_vbox), 8);
    gtk_container_add(GTK_CONTAINER(score_frame), g_ui.score_vbox);
    gtk_box_pack_start(GTK_BOX(main_hbox), score_frame, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(root_vbox), main_hbox, TRUE, TRUE, 4);

    GtkWidget *log_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_size_request(log_scroll, -1, 150);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(log_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    g_ui.log_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(g_ui.log_view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(g_ui.log_view), GTK_WRAP_WORD_CHAR);
    g_ui.log_buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(g_ui.log_view));
    gtk_container_add(GTK_CONTAINER(log_scroll), g_ui.log_view);
    gtk_box_pack_start(GTK_BOX(root_vbox), log_scroll, FALSE, FALSE, 2);

    GtkWidget *chat_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    g_ui.chat_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(g_ui.chat_entry), "在房間內輸入聊天訊息並按 Enter...");
    g_ui.btn_chat = gtk_button_new_with_label("送出聊天");
    g_signal_connect(g_ui.chat_entry, "activate", G_CALLBACK(on_chat_send), NULL);
    g_signal_connect(g_ui.btn_chat, "clicked", G_CALLBACK(on_chat_send), NULL);
    gtk_box_pack_start(GTK_BOX(chat_bar), g_ui.chat_entry, TRUE, TRUE, 2);
    gtk_box_pack_start(GTK_BOX(chat_bar), g_ui.btn_chat, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(root_vbox), chat_bar, FALSE, FALSE, 2);

    pthread_mutex_lock(&g_net_mutex);
    memset(&g_net, 0, sizeof(g_net));
    pthread_mutex_unlock(&g_net_mutex);

    if (pthread_create(&g_net.recv_tid, NULL, gui_recv_thread_fn, NULL) == 0) {
        g_net.recv_thread_running = true;
    }

    gtk_widget_show_all(g_ui.window);
    gui_refresh_status();
    gui_refresh_scoreboard();
    gui_refresh_hand();
    gui_refresh_pool();

    gtk_main();

    g_net.recv_stop = 1;
    if (g_net.recv_thread_running) {
        pthread_join(g_net.recv_tid, NULL);
        g_net.recv_thread_running = false;
    }
    if (g_ui.window) {
        gtk_widget_destroy(g_ui.window);
        g_ui.window = NULL;
    }
}

// 主程式：連線建立與 CLI / GUI 模式切換調度
int main(int argc, char *argv[]) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stdin, NULL, _IONBF, 0);

    g_argc = argc;
    g_argv = argv;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_sigint);

    const char *server_host = "172.21.197.248";
    int port = DEFAULT_PORT;
    const char *init_nick = NULL;

    if (argc >= 2) server_host = argv[1];
    if (argc >= 3) port = atoi(argv[2]);
    if (argc >= 4) init_nick = argv[3];
    if (argc >= 5) {
        if (strcmp(argv[4], "--gui") == 0) g_gui_mode = true;
        else if (strcmp(argv[4], "--cli") == 0) g_gui_mode = false;
    }

    memset(&g_cli, 0, sizeof(g_cli));
    memset(&g_ui, 0, sizeof(g_ui));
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

    while (g_client_running) {
        if (g_gui_mode) {
            run_gtk_gui_mode();
        } else {
            run_cli_mode();
        }
    }

    close(sock_fd);
    return EXIT_SUCCESS;
}
