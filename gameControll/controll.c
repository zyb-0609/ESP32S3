#include <fcntl.h>
#include <nuttx/config.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <nuttx/input/buttons.h>
#include <sys/socket.h>

#define SERVER_IP "192.168.253.69"
#define SERVER_PORT 8080

#define BIT_INDEX_UP 2 // K3 (GPIO 2) -> 向上
#define BIT_INDEX_DOWN 3 // K4 (GPIO 4) -> 向下
#define BIT_INDEX_BOOT 1 // K2 (GPIO 1) -> 确认
#define BIT_INDEX_LEFT 4 // K5 (GPIO 5) -> 向左
#define BIT_INDEX_RIGHT 5 // K6 (GPIO 6) -> 向右

static void send_single_cmd(int socket_fd, char cmd)
{
    if (socket_fd < 0)
        return;
    send(socket_fd, &cmd, 1, 0);
    usleep(1000);
}

int main(int argc, char* argv[])
{
    int btn_fd = -1;
    int socket_fd = -1;
    struct sockaddr_in server_addr;
    btn_buttonset_t prev_mask = 0;

    // 用于计算 1 秒无按键静默时间的计数器
    int heartbeat_ticks = 0;

    btn_fd = open("/dev/buttons", O_RDONLY | O_NONBLOCK);
    if (btn_fd < 0) {
        printf("错误：无法打开 /dev/buttons\n");
        return -1;
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(SERVER_PORT);
    server_addr.sin_addr.s_addr = inet_addr(SERVER_IP);

    while (1) {
        if (socket_fd < 0) {
            socket_fd = socket(AF_INET, SOCK_STREAM, 0);
            if (socket_fd < 0) {
                sleep(2);
                continue;
            }

            int opt = 1;
            setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

            if (connect(socket_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
                close(socket_fd);
                socket_fd = -1;
                sleep(2);
                continue;
            }

            prev_mask = 0;
            heartbeat_ticks = 0;
        }

        btn_buttonset_t first_mask = 0;
        ssize_t nbytes = read(btn_fd, &first_mask, sizeof(btn_buttonset_t));

        bool action_triggered = false;

        if (nbytes > 0 && first_mask != prev_mask) {
            usleep(10000); // 10ms 消抖
            btn_buttonset_t second_mask = 0;
            read(btn_fd, &second_mask, sizeof(btn_buttonset_t));

            if (first_mask == second_mask) {
                btn_buttonset_t curr_mask = first_mask;
                action_triggered = true; // 标记本帧有真实物理按键动作

                // ---- 左方向键 ----
                bool curr_left = (curr_mask & (1 << BIT_INDEX_LEFT)) != 0;
                bool prev_left = (prev_mask & (1 << BIT_INDEX_LEFT)) != 0;
                if (curr_left && !prev_left)
                    send_single_cmd(socket_fd, 'L');
                else if (!curr_left && prev_left)
                    send_single_cmd(socket_fd, 'l');

                // ---- 右方向键 ----
                bool curr_right = (curr_mask & (1 << BIT_INDEX_RIGHT)) != 0;
                bool prev_right = (prev_mask & (1 << BIT_INDEX_RIGHT)) != 0;
                if (curr_right && !prev_right)
                    send_single_cmd(socket_fd, 'R');
                else if (!curr_right && prev_right)
                    send_single_cmd(socket_fd, 'r');

                // ---- 上方向键 ----
                bool curr_up = (curr_mask & (1 << BIT_INDEX_UP)) != 0;
                bool prev_up = (prev_mask & (1 << BIT_INDEX_UP)) != 0;
                if (curr_up && !prev_up)
                    send_single_cmd(socket_fd, 'W');
                else if (!curr_up && prev_up)
                    send_single_cmd(socket_fd, 'w');

                // ---- 下方向键 ----
                bool curr_down = (curr_mask & (1 << BIT_INDEX_DOWN)) != 0;
                bool prev_down = (prev_mask & (1 << BIT_INDEX_DOWN)) != 0;
                if (curr_down && !prev_down)
                    send_single_cmd(socket_fd, 'S');
                else if (!curr_down && prev_down)
                    send_single_cmd(socket_fd, 's');

                // ---- 确认键 ----
                bool curr_confirm = (curr_mask & (1 << BIT_INDEX_BOOT)) != 0;
                bool prev_confirm = (prev_mask & (1 << BIT_INDEX_BOOT)) != 0;
                if (curr_confirm && !prev_confirm) {
                    send_single_cmd(socket_fd, 'O');
                }

                prev_mask = curr_mask;
            }
        }

        /* =========================================================================
         * 【核心新增】心跳流动态控制：若没有任何按键触发，累计满 1 秒强制抛出 'm'
         * ========================================================================= */
        if (action_triggered) {
            heartbeat_ticks = 0; // 只要按了键，就重置心跳计时
        } else {
            heartbeat_ticks++;
            if (heartbeat_ticks >= 50) { // 50 * 20ms = 1000ms = 1s
                send_single_cmd(socket_fd, 'm'); // 发送心跳占位字符
                heartbeat_ticks = 0; // 重新计算下一秒
            }
        }

        usleep(20000); // 维持标准 20ms 主执行步进
    }

    if (btn_fd >= 0)
        close(btn_fd);
    if (socket_fd >= 0)
        close(socket_fd);
    return 0;
}