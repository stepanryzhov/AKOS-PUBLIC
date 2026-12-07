#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "net.h"

typedef struct {
    int fd;
    long long request;
    char reply[DATAGRAM_SIZE + 1];
} Connection;

// Только данные, полученные от сервера, без чужих бюджетов и таблиц резервов.
typedef struct {
    LotState state;
    int price;
    int step;
    int leader;
    int round;
    int excluded;
    long long closes_at;
} LotView;

typedef struct {
    int started;
    int paused;
    long long now;
    int tick_ms;
    int strategy;
    int delay;
    int budget;
    int reserved;
    int lot_count;
    Bid bid;
    LotView lots[MAX_LOTS];
} View;

static char* exchange(Connection* connection, const char* command, int* status) {
    *status = 1;
    char* reply = net_request(connection->fd, ++connection->request, command, connection->reply);
    if (!reply) {
        if (!interrupted) perror("Обмен по UDP");
    } else if (!strncmp(reply, "ERROR ", 6)) {
        dprintf(STDERR_FILENO, "%s\n", reply + 6);
    } else if (!strncmp(reply, "DONE ", 5)) {
        int code = parse_number(reply + 5, 0, 255);
        if (code >= 0) *status = code;
        else dprintf(STDERR_FILENO, "Некорректный код завершения сервера.\n");
    } else {
        return reply;
    }
    return NULL;
}

static char* next_line(char** cursor) {
    char* line = *cursor;
    char* end = strchr(line, '\n');
    if (!end) return NULL;
    *end = '\0';
    *cursor = end + 1;
    return line;
}

static int read_state(char* reply, Role role, View* view) {
    char extra;
    char* line = next_line(&reply);
    if (!line || sscanf(line, "STATE %d %d %lld %d%c", &view->started, &view->paused,
                        &view->now, &view->tick_ms, &extra) != 4 ||
        view->tick_ms < 1 || view->tick_ms > 10000) return -1;

    if (role == LOT_CLIENT) {
        LotView* lot = &view->lots[0];
        int state;
        line = next_line(&reply);
        if (!line || sscanf(line, "LOT %d %d %d %d %lld%c", &state, &lot->price, &lot->leader,
                            &lot->round, &lot->closes_at, &extra) != 5 ||
            state < WAITING || state > CANCELLED) return -1;
        lot->state = (LotState)state;
        return *reply ? -1 : 0;
    }

    line = next_line(&reply);
    if (!line || sscanf(line, "PARTICIPANT %d %d %d %d %d %d %d %d %lld%c",
                        &view->strategy, &view->delay, &view->budget, &view->reserved,
                        &view->lot_count, &view->bid.lot, &view->bid.amount, &view->bid.round,
                        &view->bid.due, &extra) != 9 ||
        view->lot_count < 1 || view->lot_count > MAX_LOTS ||
        view->bid.lot < -1 || view->bid.lot >= view->lot_count) return -1;
    for (int i = 0; i < view->lot_count; ++i) {
        LotView* lot = &view->lots[i];
        int state;
        line = next_line(&reply);
        if (!line || sscanf(line, "LOT %d %d %d %d %d %d%c", &state, &lot->price, &lot->step,
                            &lot->leader, &lot->round, &lot->excluded, &extra) != 6 ||
            state < WAITING || state > CANCELLED) return -1;
        lot->state = (LotState)state;
    }
    return *reply ? -1 : 0;
}

static int observe(Connection* connection, const char* command) {
    while (!interrupted) {
        int status;
        char* reply = exchange(connection, command, &status);
        if (!reply) return status;
        if (strncmp(reply, "TEXT\n", 5)) {
            dprintf(STDERR_FILENO, "Некорректный ответ наблюдателю.\n");
            return 1;
        }
        const char* text = reply + 5;
        if (write_all(STDOUT_FILENO, text, strlen(text)) < 0) {
            perror("Вывод наблюдателя");
            return 1;
        }
        command = "WATCH";
        if (!*text) pause_ms(50);
    }
    return 128 + interrupted;
}

static Bid choose_bid(const View* view, int participant) {
    // Правило из HW3: первый открытый лот, где участник не лидирует и не исключён.
    for (int i = 0; i < view->lot_count; ++i) {
        const LotView* lot = &view->lots[i];
        if (lot->state != OPEN || lot->leader == participant || lot->excluded) continue;
        return (Bid){.lot = i, .amount = lot->price + (view->strategy + 1) * lot->step,
                     .round = lot->round};
    }
    return (Bid){.lot = -1};
}

static int work(Connection* connection, Role role, int index, const char* command) {
    View view = {0};
    int previous_budget = -1, previous_reserved = -1;
    LotView previous_lot = {.state = CANCELLED};
    char next[64];
    while (!interrupted) {
        int status;
        char* reply = exchange(connection, command, &status);
        if (!reply) {
            if (status != 1) dprintf(STDOUT_FILENO, "Сервер завершил аукцион, код %d.\n", status);
            return status;
        }
        if (read_state(reply, role, &view) < 0) {
            dprintf(STDERR_FILENO, "Некорректный снимок аукциона.\n");
            return 1;
        }
        if (role == PARTICIPANT && (view.budget != previous_budget || view.reserved != previous_reserved)) {
            dprintf(STDOUT_FILENO, "Участник %d: t=%lld, бюджет %d, резерв %d, доступно %d.\n",
                    index + 1, view.now, view.budget, view.reserved, view.budget - view.reserved);
            previous_budget = view.budget;
            previous_reserved = view.reserved;
        }
        if (role == LOT_CLIENT) {
            const LotView* lot = &view.lots[0];
            if (lot->state != previous_lot.state || lot->price != previous_lot.price ||
                lot->round != previous_lot.round || lot->closes_at != previous_lot.closes_at) {
                dprintf(STDOUT_FILENO, "Лот %d: t=%lld, %s, раунд %d, цена %d, лидер %d, закрытие t=%lld.\n",
                        index + 1, view.now, lot_state_name(lot->state), lot->round,
                        lot->price, lot->leader + 1, lot->closes_at);
                previous_lot = *lot;
            }
        }
        snprintf(next, sizeof(next), "VIEW");
        if (view.started && !view.paused) {
            if (role == LOT_CLIENT) {
                const LotView* lot = &view.lots[0];
                if (lot->state == OPEN && view.now >= lot->closes_at)
                    snprintf(next, sizeof(next), "CLOSE %d", lot->round);
            } else if (view.bid.lot >= 0) {
                if (view.now >= view.bid.due) {
                    snprintf(next, sizeof(next), "BID");
                    dprintf(STDOUT_FILENO, "Ставка: лот %d, сумма %d, раунд %d.\n",
                            view.bid.lot + 1, view.bid.amount, view.bid.round);
                }
            } else {
                Bid bid = choose_bid(&view, index);
                if (bid.lot >= 0) {
                    snprintf(next, sizeof(next), "PLAN %d %d %d", bid.lot + 1, bid.amount, bid.round);
                    dprintf(STDOUT_FILENO, "Подготовка: лот %d, сумма %d, задержка %d тактов.\n",
                            bid.lot + 1, bid.amount, view.delay);
                }
            }
        }
        command = next;
        pause_ms(worker_poll_ms(view.tick_ms));
    }
    return 128 + interrupted;
}

int main(int argc, char** argv) {
    Role role = CLIENT_ROLE;
    const char* address = NULL;
    int port = 0, index = 0, option;
    while ((option = getopt(argc, argv, "a:p:i:h")) != -1) {
        if (option == 'a') address = optarg;
        else if (option == 'p') {
            port = parse_number(optarg, 1, 65535);
            if (port < 0) goto invalid;
        } else if (option == 'i' && role != OBSERVER) {
            index = parse_number(optarg, 1, role == LOT_CLIENT ? MAX_LOTS : MAX_PARTICIPANTS);
            if (index < 0) goto invalid;
        } else if (option == 'h') {
            dprintf(STDOUT_FILENO, "%s -a IPv4 -p порт%s\n",
                    argv[0], role == OBSERVER ? "" : " -i номер (с 1)");
            return 0;
        } else goto invalid;
    }
    if (optind != argc || !address || port < 1 || (role != OBSERVER && index < 1)) goto invalid;
    if (signals_init() < 0) { perror("sigaction"); return 1; }
    int fd = net_connect(address, port);
    if (fd < 0) {
        if (!interrupted) perror("Сокет UDP");
        return interrupted ? 128 + interrupted : 1;
    }
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    // Новому процессу дают другую начальную нумерацию даже при повторном использовании порта.
    Connection connection = {.fd = fd, .request = now.tv_sec * 1000000000LL + now.tv_nsec};
    char join[64];
    snprintf(join, sizeof(join), "JOIN %d %d", (int)role, index);
    int status = role == OBSERVER ? observe(&connection, join)
                                  : work(&connection, role, index - 1, join);
    net_leave(fd, ++connection.request);
    close(fd);
    return interrupted ? 128 + interrupted : status;
invalid:
    dprintf(STDERR_FILENO, "Некорректные параметры. Справка: %s -h.\n", argv[0]);
    return 1;
}
