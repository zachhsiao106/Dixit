#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#define DEFAULT_PORT        8888
#define DEFAULT_TIMEOUT_SEC 60
#define MAX_ROOMS           16
#define MAX_CLIENTS         64
#define MAX_PLAYERS_IN_ROOM 6
#define MIN_PLAYERS_TO_PLAY 3
#define HAND_SIZE           6
#define MAX_WORDS_DB        1000
#define WINNING_SCORE       30
#define MAX_NICK_LEN        32
#define MAX_ROOM_LEN        32
#define MAX_WORD_LEN        64
#define MAX_CLUE_LEN        256
#define MAX_LINE_LEN        2048

#define ANSI_RESET          "\033[0m"
#define ANSI_BOLD           "\033[1m"
#define ANSI_RED            "\033[1;31m"
#define ANSI_GREEN          "\033[1;32m"
#define ANSI_YELLOW         "\033[1;33m"
#define ANSI_BLUE           "\033[1;34m"
#define ANSI_MAGENTA        "\033[1;35m"
#define ANSI_CYAN           "\033[1;36m"
#define ANSI_CLEAR_SCREEN   "\033[2J\033[H"


//狀態定義
typedef enum {
    STATE_LOBBY = 0,
    STATE_WAITING = 1,
    STATE_STORYTELLER_TURN = 2,
    STATE_OTHERS_SUBMIT = 3,
    STATE_VOTING = 4,
    STATE_GAME_OVER = 5,
    STATE_ROUND_WAIT = 6
} GameState;

static inline const char* state_to_str(GameState st) {
    switch (st) {
        case STATE_LOBBY:            return "STATE_LOBBY (大廳)";
        case STATE_WAITING:          return "STATE_WAITING (房間等待中)";
        case STATE_STORYTELLER_TURN: return "STATE_STORYTELLER_TURN (說書人出題階段)";
        case STATE_OTHERS_SUBMIT:    return "STATE_OTHERS_SUBMIT (選擇混淆詞階段)";
        case STATE_VOTING:           return "STATE_VOTING (投票猜測階段)";
        case STATE_GAME_OVER:        return "STATE_GAME_OVER (對局結束)";
        case STATE_ROUND_WAIT:       return "STATE_ROUND_WAIT (回合結算等待中)";
        default:                     return "STATE_UNKNOWN";
    }
}

// 唯一訊息型態代碼定義

typedef enum {
    MSG_REQ_NICK        = 101,
    MSG_REQ_ROOMS       = 102,
    MSG_REQ_JOIN        = 103,
    MSG_REQ_LEAVE       = 104,
    MSG_REQ_START       = 105,
    MSG_REQ_STORY       = 106,
    MSG_REQ_PICK        = 107,
    MSG_REQ_VOTE        = 108,
    MSG_REQ_SAVE        = 109,
    MSG_REQ_LOAD        = 110,
    MSG_REQ_CHAT        = 111,
    MSG_REQ_SURRENDER   = 112,
    MSG_REQ_QUIT        = 113,

    MSG_RES_WELCOME     = 201,
    MSG_RES_ROOM_JOIN   = 202,
    MSG_RES_STATE       = 203,
    MSG_RES_HAND        = 204,
    MSG_RES_DIALOG      = 205,
    MSG_RES_CLUE        = 206,
    MSG_RES_POOL        = 207,
    MSG_RES_RESULT      = 208,
    MSG_RES_TIMER       = 209,
    MSG_RES_INFO        = 210,
    MSG_RES_ERROR       = 211,
    MSG_RES_GAMEOVER    = 212
} MessageType;

#endif
