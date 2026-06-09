#include <fcntl.h>
#include <lvgl/lvgl.h>
#include <math.h>
#include <nuttx/config.h>
#include <nuttx/input/buttons.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h> // 引入获取微秒级系统时间戳结构体

#define CANVAS_WIDTH 240
#define CANVAS_HEIGHT 320
#define BRICK_ROWS 3
#define BRICK_COLS 5
#define BALL_SPEED 5.0f

#define GRID_SIZE 8
#define GRID_COLS 30
#define GRID_ROWS 40

typedef enum {
    STATE_HANDSHAKE,
    STATE_GAME_SELECT,
    STATE_DIFFICULTY_SELECT,
    STATE_PLAYING,
    STATE_CLEAR_OPTIONS,
    STATE_GAMEOVER_OPTIONS
} GameState_t;

// 使用 volatile 保证多线程/多核间状态立即可见
static volatile GameState_t game_state = STATE_HANDSHAKE;
static int menu_index = 0;
static bool is_easy_mode = false;
static int current_game = 0;

static int btn_fd = -1;
static lv_obj_t* canvas;
static lv_obj_t* waiting_label;

static int server_fd = -1;
static volatile int client_fd = -1;
static uint8_t* canvas_buffer = NULL;

static volatile bool remote_left_pressed = false;
static volatile bool remote_right_pressed = false;
static volatile bool remote_up_pressed = false;
static volatile bool remote_down_pressed = false;
static volatile bool remote_confirm_triggered = false;

/* =========================================================================
 * 【应用层心跳机制定义】定义上一次网络刷新时间戳变量及系统时间获取函数
 * ========================================================================= */
static volatile uint32_t last_heartbeat_time = 0;

// 获取当前系统毫秒级时间戳 (秒*1000 + 微秒/1000)
static uint32_t get_system_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (tv.tv_sec * 1000) + (tv.tv_usec / 1000);
}

// --- 打砖块数据结构 ---
typedef struct {
    float x, y;
    float vx, vy;
    int radius;
} Ball_t;
typedef struct {
    int x, y;
    int width;
    int height;
    int speed;
} Paddle_t;
typedef struct {
    int x, y;
    int width;
    int height;
    bool is_alive;
    lv_color_t color;
} Brick_t;

static Ball_t ball;
static Paddle_t paddle;
static Brick_t bricks[BRICK_ROWS * BRICK_COLS];
static bool game_over = false;
static int score = 0;

// --- 贪吃蛇数据结构 ---
typedef struct {
    int x, y;
} SnakePoint_t;
static SnakePoint_t snake_body[150];
static int snake_length = 0;
static int snake_dir_x = 0;
static int snake_dir_y = -1;
static int snake_food_x = 0;
static int snake_food_y = 0;
static int snake_portal_x = 0;
static int snake_portal_y = 0;
static bool snake_portal_open = false;
static bool snake_entering_portal = false;
static int snake_foods_eaten = 0;
static int snake_wall_grace_ticks = 0;

/* =========================================================================
 * 【核心重构】引入浮点数位移蓄水池与线性速度增幅变量
 * ========================================================================= */
static float snake_move_accum = 0.0f;
static float snake_speed_accum = 0.0f;

static void spawn_snake_food(void)
{
    bool valid = false;
    while (!valid) {
        snake_food_x = rand() % GRID_COLS;
        snake_food_y = rand() % GRID_ROWS;
        valid = true;
        for (int i = 0; i < snake_length; i++) {
            if (snake_body[i].x == snake_food_x && snake_body[i].y == snake_food_y) {
                valid = false;
                break;
            }
        }
    }
}

static void update_menu_ui(void)
{
    char buf[256];
    switch (game_state) {
    case STATE_HANDSHAKE:
        lv_label_set_text(waiting_label, "WAITING FOR GAMEPAD...\n\nPlease connect your\nGamepad via TCP (8080)");
        break;
    case STATE_GAME_SELECT:
        snprintf(buf, sizeof(buf), "--- GAME SELECT ---\n\n%s Brick Breaker\n%s Snake Game",
            (menu_index == 0) ? " >" : "  ", (menu_index == 1) ? " >" : "  ");
        lv_label_set_text(waiting_label, buf);
        break;
    case STATE_DIFFICULTY_SELECT:
        snprintf(buf, sizeof(buf), "--- DIFFICULTY ---\n\n%s Easy Mode\n%s Hard Mode\n%s Back",
            (menu_index == 0) ? " >" : "  ", (menu_index == 1) ? " >" : "  ", (menu_index == 2) ? " >" : "  ");
        lv_label_set_text(waiting_label, buf);
        break;
    case STATE_CLEAR_OPTIONS:
        if (is_easy_mode) {
            snprintf(buf, sizeof(buf), "--- STAGE CLEAR! ---\n\n%s Increase Difficulty\n%s Restart Current Mode\n%s Exit to Menu",
                (menu_index == 0) ? " >" : "  ", (menu_index == 1) ? " >" : "  ", (menu_index == 2) ? " >" : "  ");
        } else {
            snprintf(buf, sizeof(buf), "--- GAME COMPLETED! ---\n\n%s Replay Game (Easy)\n%s Exit to Difficulty",
                (menu_index == 0) ? " >" : "  ", (menu_index == 1) ? " >" : "  ");
        }
        lv_label_set_text(waiting_label, buf);
        break;
    case STATE_GAMEOVER_OPTIONS:
        snprintf(buf, sizeof(buf), "--- GAME OVER ---\n\n%s Restart Game\n%s Exit to Menu",
            (menu_index == 0) ? " >" : "  ", (menu_index == 1) ? " >" : "  ");
        lv_label_set_text(waiting_label, buf);
        break;
    default:
        break;
    }
}

static void init_game(void)
{
    score = 0;
    game_over = false;
    snake_speed_accum = 0.0f;
    snake_move_accum = 0.0f;
    snake_wall_grace_ticks = 0;

    if (current_game == 0) {
        paddle.width = 60;
        paddle.height = 10;
        paddle.x = (CANVAS_WIDTH - paddle.width) / 2;
        paddle.y = CANVAS_HEIGHT - 20;
        paddle.speed = 6;
        ball.radius = 4;
        ball.x = CANVAS_WIDTH / 2;
        ball.y = paddle.y - ball.radius - 2;

        for (int i = 0; i < BRICK_ROWS * BRICK_COLS; i++)
            bricks[i].is_alive = false;

        if (is_easy_mode) {
            bricks[0].x = (CANVAS_WIDTH - 40) / 2;
            bricks[0].y = 60;
            bricks[0].width = 40;
            bricks[0].height = 15;
            bricks[0].is_alive = true;
            bricks[0].color = lv_color_hex(0x1E90FF);
            ball.vx = 0.0f;
            ball.vy = -BALL_SPEED;
        } else {
            int brick_w = 40;
            int brick_h = 15;
            int gap = 5;
            int offset_x = (CANVAS_WIDTH - (BRICK_COLS * (brick_w + gap) - gap)) / 2;
            int offset_y = 30;
            lv_color_t colors[BRICK_ROWS] = { lv_color_hex(0xFF4500), lv_color_hex(0x32CD32), lv_color_hex(0x1E90FF) };
            for (int r = 0; r < BRICK_ROWS; r++) {
                for (int c = 0; c < BRICK_COLS; c++) {
                    int idx = r * BRICK_COLS + c;
                    bricks[idx].x = offset_x + c * (brick_w + gap);
                    bricks[idx].y = offset_y + r * (brick_h + gap);
                    bricks[idx].width = brick_w;
                    bricks[idx].height = brick_h;
                    bricks[idx].is_alive = true;
                    bricks[idx].color = colors[r];
                }
            }
            ball.vx = 2.5f;
            ball.vy = -3.5f;
            float unit_len = sqrtf(ball.vx * ball.vx + ball.vy * ball.vy);
            ball.vx = (ball.vx / unit_len) * BALL_SPEED;
            ball.vy = (ball.vy / unit_len) * BALL_SPEED;
        }
    } else {
        snake_length = 4;
        snake_dir_x = 0;
        snake_dir_y = -1;
        snake_foods_eaten = 0;
        snake_portal_open = false;
        snake_entering_portal = false;

        int start_x = GRID_COLS / 2;
        int start_y = GRID_ROWS / 2;
        for (int i = 0; i < snake_length; i++) {
            snake_body[i].x = start_x;
            snake_body[i].y = start_y + i;
        }

        snake_portal_x = GRID_COLS / 2;
        snake_portal_y = 5;

        spawn_snake_food();
    }
}

static void advance_snake(bool turn_left, bool turn_right, bool turn_up, bool turn_down, bool any_held)
{
    if (turn_left && snake_dir_x == 0) {
        snake_dir_x = -1;
        snake_dir_y = 0;
    }
    if (turn_right && snake_dir_x == 0) {
        snake_dir_x = 1;
        snake_dir_y = 0;
    }
    if (turn_up && snake_dir_y == 0) {
        snake_dir_x = 0;
        snake_dir_y = -1;
    }
    if (turn_down && snake_dir_y == 0) {
        snake_dir_x = 0;
        snake_dir_y = 1;
    }

    float base_spd = is_easy_mode ? 0.15f : 0.30f;
    float max_spd = is_easy_mode ? 1.50f : 3.00f;

    if (any_held && !snake_entering_portal) {
        snake_speed_accum += 0.08f;
        if (base_spd + snake_speed_accum > max_spd) {
            snake_speed_accum = max_spd - base_spd;
        }
    } else {
        snake_speed_accum = 0.0f;
    }

    float current_spd = base_spd + snake_speed_accum;
    snake_move_accum += current_spd;

    while (snake_move_accum >= 1.0f) {
        snake_move_accum -= 1.0f;

        if (snake_entering_portal) {
            snake_length--;
            if (snake_length <= 0) {
                snake_entering_portal = false;
                if (is_easy_mode) {
                    is_easy_mode = false;
                    init_game();
                } else {
                    game_state = STATE_CLEAR_OPTIONS;
                    menu_index = 0;
                    lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_remove_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
                    update_menu_ui();
                }
                break;
            }
            continue;
        }

        SnakePoint_t next_head = { snake_body[0].x + snake_dir_x, snake_body[0].y + snake_dir_y };

        if (next_head.x < 0 || next_head.x >= GRID_COLS || next_head.y < 0 || next_head.y >= GRID_ROWS) {
            snake_wall_grace_ticks++;
            if (snake_wall_grace_ticks <= 2) {
                snake_move_accum = 0.0f;
                return;
            } else {
                goto snake_dead;
            }
        }
        snake_wall_grace_ticks = 0;

        for (int i = 1; i < snake_length - 1; i++) {
            if (next_head.x == snake_body[i].x && next_head.y == snake_body[i].y)
                goto snake_dead;
        }

        if (snake_portal_open && next_head.x == snake_portal_x && next_head.y == snake_portal_y) {
            snake_entering_portal = true;
            break;
        }

        if (next_head.x == snake_food_x && next_head.y == snake_food_y) {
            snake_foods_eaten++;
            score += 20;
            for (int i = snake_length; i > 0; i--)
                snake_body[i] = snake_body[i - 1];
            snake_body[0] = next_head;
            snake_length++;

            int target = is_easy_mode ? 1 : 5;
            if (snake_foods_eaten >= target) {
                snake_portal_open = true;
                snake_food_x = -1;
                snake_food_y = -1;
            } else {
                spawn_snake_food();
            }
        } else {
            for (int i = snake_length - 1; i > 0; i--)
                snake_body[i] = snake_body[i - 1];
            snake_body[0] = next_head;
        }
    }
    return;

snake_dead:
    game_state = STATE_GAMEOVER_OPTIONS;
    menu_index = 0;
    snake_move_accum = 0.0f;
    lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
    update_menu_ui();
}

static void update_game(bool move_left, bool move_right, bool turn_up, bool turn_down, bool any_held, bool btn_reset)
{
    if (current_game == 0) {
        if (game_over) {
            if (btn_reset)
                init_game();
            return;
        }
        if (move_left) {
            paddle.x -= paddle.speed;
            if (paddle.x < 0)
                paddle.x = 0;
        }
        if (move_right) {
            paddle.x += paddle.speed;
            if (paddle.x + paddle.width > CANVAS_WIDTH)
                paddle.x = CANVAS_WIDTH - paddle.width;
        }
        ball.x += ball.vx;
        ball.y += ball.vy;

        if (ball.x - ball.radius <= 0) {
            ball.vx = fabsf(ball.vx);
            ball.x = ball.radius + 0.1f;
        } else if (ball.x + ball.radius >= CANVAS_WIDTH) {
            ball.vx = -fabsf(ball.vx);
            ball.x = CANVAS_WIDTH - ball.radius - 0.1f;
        }
        if (ball.y - ball.radius <= 0) {
            ball.vy = fabsf(ball.vy);
            ball.y = ball.radius + 0.1f;
        } else if (ball.y + ball.radius >= CANVAS_HEIGHT) {
            game_state = STATE_GAMEOVER_OPTIONS;
            menu_index = 0;
            lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
            update_menu_ui();
            return;
        }

        if (ball.vy > 0 && ball.y + ball.radius >= paddle.y && ball.y - ball.radius <= paddle.y + paddle.height) {
            if (ball.x >= paddle.x && ball.x <= paddle.x + paddle.width) {
                ball.y = paddle.y - ball.radius - 0.1f;
                float hit_pos = (ball.x - paddle.x) / paddle.width;
                float bounce_angle = 140.0f - (hit_pos * 100.0f);
                if (!is_easy_mode && fabsf(bounce_angle - 90.0f) < 4.0f)
                    bounce_angle += (ball.vx >= 0.0f) ? 5.0f : -5.0f;
                float rad = bounce_angle * 3.1415926f / 180.0f;
                ball.vx = cosf(rad) * BALL_SPEED;
                ball.vy = -sinf(rad) * BALL_SPEED;
            }
        }

        int alive_bricks = 0;
        for (int i = 0; i < BRICK_ROWS * BRICK_COLS; i++) {
            if (!bricks[i].is_alive)
                continue;
            alive_bricks++;
            Brick_t* b = &bricks[i];
            if (ball.x + ball.radius >= b->x && ball.x - ball.radius <= b->x + b->width && ball.y + ball.radius >= b->y && ball.y - ball.radius <= b->y + b->height) {
                bricks[i].is_alive = false;
                score += 10;
                alive_bricks--;
                float overlap_x = (ball.vx > 0) ? (ball.x + ball.radius - b->x) : (b->x + b->width - (ball.x - ball.radius));
                float overlap_y = (ball.vy > 0) ? (ball.y + ball.radius - b->y) : (b->y + b->height - (ball.y - ball.radius));
                if (overlap_x < overlap_y) {
                    if (ball.vx > 0) {
                        ball.vx = -fabsf(ball.vx);
                        ball.x = b->x - ball.radius - 0.2f;
                    } else {
                        ball.vx = fabsf(ball.vx);
                        ball.x = b->x + b->width + ball.radius + 0.2f;
                    }
                } else {
                    if (ball.vy > 0) {
                        ball.vy = -fabsf(ball.vy);
                        ball.y = b->y - ball.radius - 0.2f;
                    } else {
                        ball.vy = fabsf(ball.vy);
                        ball.y = b->y + b->height + ball.radius + 0.2f;
                    }
                }
                break;
            }
        }
        if (alive_bricks == 0) {
            game_state = STATE_CLEAR_OPTIONS;
            menu_index = 0;
            lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
            update_menu_ui();
            return;
        }
        if (!is_easy_mode && fabsf(ball.vx) < 0.6f) {
            ball.vx = (ball.vx >= 0.0f) ? 0.6f : -0.6f;
            ball.vy = sqrtf(BALL_SPEED * BALL_SPEED - ball.vx * ball.vx) * (ball.vy > 0.0f ? 1.0f : -1.0f);
        }
    } else {
        advance_snake(move_left, move_right, turn_up, turn_down, any_held);
    }
}

static void draw_game(void)
{
    lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_rect_dsc_t rect_dsc;
    lv_draw_rect_dsc_init(&rect_dsc);
    rect_dsc.bg_opa = LV_OPA_COVER;

    if (current_game == 0) {
        rect_dsc.bg_color = lv_color_white();
        rect_dsc.radius = 3;
        lv_area_t paddle_coords = { .x1 = paddle.x, .y1 = paddle.y, .x2 = paddle.x + paddle.width - 1, .y2 = paddle.y + paddle.height - 1 };
        lv_draw_rect(&layer, &rect_dsc, &paddle_coords);
        rect_dsc.radius = 2;
        for (int i = 0; i < BRICK_ROWS * BRICK_COLS; i++) {
            if (bricks[i].is_alive) {
                rect_dsc.bg_color = bricks[i].color;
                lv_area_t brick_coords = { .x1 = bricks[i].x, .y1 = bricks[i].y, .x2 = bricks[i].x + bricks[i].width - 1, .y2 = bricks[i].y + bricks[i].height - 1 };
                lv_draw_rect(&layer, &rect_dsc, &brick_coords);
            }
        }
        rect_dsc.bg_color = lv_palette_main(LV_PALETTE_AMBER);
        rect_dsc.radius = 4;
        lv_area_t ball_coords = { .x1 = (int)ball.x - ball.radius, .y1 = (int)ball.y - ball.radius, .x2 = (int)ball.x + ball.radius - 1, .y2 = (int)ball.y + ball.radius - 1 };
        lv_draw_rect(&layer, &rect_dsc, &ball_coords);
    } else {
        if (snake_portal_open) {
            rect_dsc.bg_color = lv_palette_main(LV_PALETTE_PURPLE);
            rect_dsc.radius = 4;
            lv_area_t portal_coords = { .x1 = snake_portal_x * GRID_SIZE, .y1 = snake_portal_y * GRID_SIZE, .x2 = (snake_portal_x + 1) * GRID_SIZE - 1, .y2 = (snake_portal_y + 1) * GRID_SIZE - 1 };
            lv_draw_rect(&layer, &rect_dsc, &portal_coords);
        }
        if (!snake_entering_portal && snake_food_x >= 0 && snake_food_y >= 0) {
            rect_dsc.bg_color = lv_palette_main(LV_PALETTE_RED);
            rect_dsc.radius = 1;
            lv_area_t food_coords = { .x1 = snake_food_x * GRID_SIZE, .y1 = snake_food_y * GRID_SIZE, .x2 = (snake_food_x + 1) * GRID_SIZE - 1, .y2 = (snake_food_y + 1) * GRID_SIZE - 1 };
            lv_draw_rect(&layer, &rect_dsc, &food_coords);
        }
        for (int i = 0; i < snake_length; i++) {
            rect_dsc.bg_color = (i == 0) ? lv_palette_main(LV_PALETTE_LIGHT_GREEN) : lv_palette_main(LV_PALETTE_GREEN);
            rect_dsc.radius = 2;
            lv_area_t body_coords = { .x1 = snake_body[i].x * GRID_SIZE + 1, .y1 = snake_body[i].y * GRID_SIZE + 1, .x2 = (snake_body[i].x + 1) * GRID_SIZE - 1, .y2 = (snake_body[i].y + 1) * GRID_SIZE - 1 };
            lv_draw_rect(&layer, &rect_dsc, &body_coords);
        }
    }
    lv_canvas_finish_layer(canvas, &layer);
}

static void* tcp_network_thread(void* arg)
{
    while (1) {
        if (server_fd >= 0) {
            if (client_fd < 0) {
                struct sockaddr_in client_addr;
                socklen_t addr_len = sizeof(client_addr);
                int new_fd = accept(server_fd, (struct sockaddr*)&client_addr, &addr_len);
                if (new_fd >= 0) {
                    int flags = fcntl(new_fd, F_GETFL, 0);
                    fcntl(new_fd, F_SETFL, flags | O_NONBLOCK);
                    int opt = 1;
                    setsockopt(new_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

                    /* =========================================================================
                     * 【核心改动】新连接建立成功，立刻初始化看门狗时间戳，防止首次握手瞬间判死
                     * ========================================================================= */
                    last_heartbeat_time = get_system_ms();
                    client_fd = new_fd;
                }
            }
            if (client_fd >= 0) {
                char rx_buf[64];
                ssize_t len;
                while ((len = recv(client_fd, rx_buf, sizeof(rx_buf) - 1, 0)) > 0) {

                    /* =========================================================================
                     * 【核心改动】只要接收到大于 0 字节的数据（无论按键还是心跳 'm'），刷新时间戳
                     * ========================================================================= */
                    last_heartbeat_time = get_system_ms();

                    for (int i = 0; i < len; i++) {
                        // 过滤掉应用层纯心跳字符 'm'，不对游戏按键状态产生任何物理污染
                        if (rx_buf[i] == 'm') {
                            continue;
                        }

                        if (rx_buf[i] == 'L')
                            remote_left_pressed = true;
                        else if (rx_buf[i] == 'l')
                            remote_left_pressed = false;
                        else if (rx_buf[i] == 'R')
                            remote_right_pressed = true;
                        else if (rx_buf[i] == 'r')
                            remote_right_pressed = false;
                        else if (rx_buf[i] == 'W')
                            remote_up_pressed = true;
                        else if (rx_buf[i] == 'w')
                            remote_up_pressed = false;
                        else if (rx_buf[i] == 'S')
                            remote_down_pressed = true;
                        else if (rx_buf[i] == 's')
                            remote_down_pressed = false;
                        else if (rx_buf[i] == 'o' || rx_buf[i] == 'O')
                            remote_confirm_triggered = true;
                    }
                }
                if (len == 0 || (len < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(client_fd);
                    client_fd = -1;
                    remote_left_pressed = false;
                    remote_right_pressed = false;
                    remote_up_pressed = false;
                    remote_down_pressed = false;
                }
            }
        }
        usleep(5000);
    }
    return NULL;
}

static void game_timer_cb(lv_timer_t* timer)
{
    static int last_status = -1;
    static bool last_up_state = false;
    static bool last_down_state = false;

    btn_buttonset_t btn_mask = 0;
    if (btn_fd >= 0)
        read(btn_fd, &btn_mask, sizeof(btn_buttonset_t));

    /* =========================================================================
     * 【核心改动】应用层软件看门狗。手柄在线时，超过 2.2 秒没有任何指令或 'm'，
     * 强行判定对方因闪断/断电而断线，直接踢回 WAITING 界面，并销毁会话。
     * ========================================================================= */
    if (client_fd >= 0 && game_state != STATE_HANDSHAKE) {
        uint32_t current_time = get_system_ms();
        if (current_time - last_heartbeat_time > 2200) { // 2200ms
            // printf("[Host WATCHDOG] 🚨 超时触发！手柄静默已超 2.2秒，强行断开旧 FD 并退回握手界面！\n");
            close(client_fd);
            client_fd = -1;

            // 彻底剥离任何方向键的残存按键锁死状态，防止小蛇失控自撞
            remote_left_pressed = false;
            remote_right_pressed = false;
            remote_up_pressed = false;
            remote_down_pressed = false;
        }
    }

    if (last_status == -1 && client_fd >= 0) {
        game_state = STATE_GAME_SELECT;
        menu_index = 0;
        update_menu_ui();
    } else if (last_status >= 0 && client_fd == -1) {
        game_state = STATE_HANDSHAKE;
        lv_obj_remove_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
        update_menu_ui();
    }
    last_status = client_fd;

    bool up_edge = (remote_up_pressed && !last_up_state);
    bool down_edge = (remote_down_pressed && !last_down_state);
    last_up_state = remote_up_pressed;
    last_down_state = remote_down_pressed;

    bool confirm = remote_confirm_triggered;
    remote_confirm_triggered = false;

    if (game_state != STATE_PLAYING && client_fd >= 0) {
        if (up_edge) {
            if ((game_state == STATE_CLEAR_OPTIONS && is_easy_mode) || game_state == STATE_DIFFICULTY_SELECT)
                menu_index = (menu_index - 1 + 3) % 3;
            else
                menu_index = (menu_index - 1 + 2) % 2;
            update_menu_ui();
        }
        if (down_edge) {
            if ((game_state == STATE_CLEAR_OPTIONS && is_easy_mode) || game_state == STATE_DIFFICULTY_SELECT)
                menu_index = (menu_index + 1) % 3;
            else
                menu_index = (menu_index + 1) % 2;
            update_menu_ui();
        }
        if (confirm) {
            if (game_state == STATE_GAME_SELECT) {
                current_game = menu_index;
                game_state = STATE_DIFFICULTY_SELECT;
                menu_index = 0;
            } else if (game_state == STATE_DIFFICULTY_SELECT) {
                if (menu_index == 0 || menu_index == 1) {
                    is_easy_mode = (menu_index == 0);
                    game_state = STATE_PLAYING;
                    lv_obj_add_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
                    init_game();
                } else if (menu_index == 2) {
                    game_state = STATE_GAME_SELECT;
                    menu_index = 0;
                }
            } else if (game_state == STATE_CLEAR_OPTIONS) {
                if (is_easy_mode) {
                    if (menu_index == 0) {
                        is_easy_mode = false;
                        game_state = STATE_PLAYING;
                        lv_obj_add_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
                        lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
                        init_game();
                    } else if (menu_index == 1) {
                        game_state = STATE_PLAYING;
                        lv_obj_add_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
                        lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
                        init_game();
                    } else if (menu_index == 2) {
                        game_state = STATE_DIFFICULTY_SELECT;
                        menu_index = 0;
                    }
                } else {
                    if (menu_index == 0) {
                        is_easy_mode = true;
                        game_state = STATE_PLAYING;
                        lv_obj_add_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
                        lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
                        init_game();
                    } else if (menu_index == 1) {
                        game_state = STATE_DIFFICULTY_SELECT;
                        menu_index = 0;
                    }
                }
            } else if (game_state == STATE_GAMEOVER_OPTIONS) {
                if (menu_index == 0) {
                    game_state = STATE_PLAYING;
                    lv_obj_add_flag(waiting_label, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
                    init_game();
                } else if (menu_index == 1) {
                    game_state = STATE_DIFFICULTY_SELECT;
                    menu_index = 0;
                }
            }
            update_menu_ui();
        }
    } else if (game_state == STATE_PLAYING) {
        bool move_left = remote_left_pressed || (btn_mask & (1 << 0));
        bool move_right = remote_right_pressed || (btn_mask & (1 << 2));
        bool turn_up = remote_up_pressed;
        bool turn_down = remote_down_pressed;
        bool btn_reset = confirm || (btn_mask & (1 << 1));

        bool any_held = move_left || move_right || turn_up || turn_down;

        update_game(move_left, move_right, turn_up, turn_down, any_held, btn_reset);
        draw_game();
    }
}

int Game_main(int argc, char* argv[])
{
    lv_nuttx_dsc_t info;
    lv_nuttx_result_t result;
    pthread_t thread_id;
    btn_fd = open("/dev/buttons", O_RDONLY | O_NONBLOCK);

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd >= 0) {
        int opt = 1;
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        setsockopt(server_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
        struct sockaddr_in server_addr;
        server_addr.sin_family = AF_INET;
        server_addr.sin_addr.s_addr = INADDR_ANY;
        server_addr.sin_port = htons(8080);
        if (bind(server_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
            close(server_fd);
            server_fd = -1;
        } else
            listen(server_fd, 1);
    }

    if (pthread_create(&thread_id, NULL, tcp_network_thread, NULL) != 0) {
        if (server_fd >= 0)
            close(server_fd);
        return -1;
    }

    lv_init();
    lv_nuttx_dsc_init(&info);
    info.fb_path = "/dev/lcd0";
    lv_nuttx_init(&info, &result);
    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x111111), 0);

    waiting_label = lv_label_create(screen);
    lv_label_set_text(waiting_label, "WAITING FOR GAMEPAD...");
    lv_obj_set_style_text_align(waiting_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(waiting_label, lv_color_white(), 0);
    lv_obj_center(waiting_label);
    update_menu_ui();

    canvas_buffer = (uint8_t*)malloc(CANVAS_WIDTH * CANVAS_HEIGHT * 2);
    if (canvas_buffer == NULL) {
        if (server_fd >= 0)
            close(server_fd);
        return -1;
    }
    canvas = lv_canvas_create(screen);
    lv_canvas_set_buffer(canvas, canvas_buffer, CANVAS_WIDTH, CANVAS_HEIGHT, LV_COLOR_FORMAT_RGB565);
    lv_obj_center(canvas);
    lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);

    lv_timer_create(game_timer_cb, 20, NULL);

    while (1) {
        lv_timer_handler();
        usleep(4000);
    }
    if (canvas_buffer)
        free(canvas_buffer);
    if (btn_fd >= 0)
        close(btn_fd);
    if (client_fd >= 0)
        close(client_fd);
    if (server_fd >= 0)
        close(server_fd);
    return 0;
}