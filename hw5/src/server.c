#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net.h"

#define MAX_CLIENTS 128
#define SNAPSHOT_SIZE 16384
#define LOG_CHUNK_SIZE 1024
#define FINISH_TIMEOUT_MS 2000

typedef struct {
    char* data;
    size_t size;
    size_t capacity;
} Text;

typedef struct {
    struct sockaddr_in peer;
    Role role;
    int index;
    long long last_seen;
    long long last_request;
    char reply[DATAGRAM_SIZE + 1];
    size_t reply_size;
    char snapshot[SNAPSHOT_SIZE];
    size_t snapshot_size;
    size_t snapshot_sent;
    off_t log_offset;
} Client;

static Client clients[MAX_CLIENTS];

static void append(Text* text, const char* format, ...) {
    if (text->size == text->capacity) return;
    size_t remaining = text->capacity - text->size;
    va_list args;
    va_start(args, format);
    int written = vsnprintf(text->data + text->size, remaining, format, args);
    va_end(args);
    if (written < 0 || (size_t)written >= remaining) text->size = text->capacity;
    else text->size += (size_t)written;
}

static int status(const Auction* a) {
    if (a->failed) return 1;
    return a->stop_signal ? 128 + a->stop_signal : 0;
}

static const char* worker_name(Role role) {
    return role == PARTICIPANT ? "участник" : "лот";
}

static void disconnect_client(Auction* a, Client* c) {
    Role role = c->role;
    int index = c->index;
    // На короткое время сохраняем номер, чтобы старый JOIN не вернул ушедшего клиента.
    c->role = NO_ROLE;
    c->last_seen = monotonic_ms();
    if (role != OBSERVER) --a->connected;
    if (a->stopped) return;
    if (role == OBSERVER) message(a, "Отключение: наблюдатель.\n");
    else message(a, "Отключение: %s %d; состояние сохранено.\n", worker_name(role), index + 1);
}

static void send_reply(int fd, const struct sockaddr_in* peer, const char* text, size_t size) {
    // Потерянный ответ клиент запросит снова с тем же номером.
    sendto(fd, text, size, 0, (const struct sockaddr*)peer, sizeof(*peer));
}

static void render_state(const Auction* a, const Client* c, Text* reply) {
    append(reply, "STATE %d %d %lld %d\n", a->started, a->paused, a->now, a->tick_ms);
    if (c->role == LOT_CLIENT) {
        const Lot* lot = &a->lots[c->index];
        append(reply, "LOT %d %d %d %d %lld\n", (int)lot->state, lot->price, lot->leader,
               lot->round, lot->closes_at);
        return;
    }
    const Participant* p = &a->participants[c->index];
    append(reply, "PARTICIPANT %d %d %d %d %d %d %d %d %lld\n", p->strategy, p->delay,
           p->budget, p->reserved, a->lot_count, p->bid.lot, p->bid.amount, p->bid.round, p->bid.due);
    for (int i = 0; i < a->lot_count; ++i) {
        const Lot* lot = &a->lots[i];
        append(reply, "LOT %d %d %d %d %d %d\n", (int)lot->state, lot->price, lot->step,
               lot->leader, lot->round, lot->excluded[c->index]);
    }
}

static void render_snapshot(const Auction* a, Text* snapshot) {
    const char* phase = "торги идут";
    if (a->stopped) phase = status(a) ? "прервано" : "завершено";
    else if (!a->started) phase = "ожидание рабочих";
    else if (a->paused) phase = "пауза";
    append(snapshot, "\n=== СНИМОК: t=%lld, %s ===\n", a->now, phase);
    append(snapshot, "Участников %d, лотов %d, одновременно %d, продление %d, отказ %d, резервы %d.\n",
           a->participant_count, a->lot_count, a->simultaneous, a->extension,
           a->refusal_rule, (int)a->reservation_rule);
    for (int i = 0; i < a->lot_count; ++i) {
        const Lot* lot = &a->lots[i];
        append(snapshot, "Лот %d: %s, раунд %d, цена %d, лидер %d, победитель %d, закрытие t=%lld; "
               "начальная цена %d, шаг %d, длительность %d.\n",
               i + 1, lot_state_name(lot->state), lot->round, lot->price, lot->leader + 1,
               lot->winner + 1, lot->closes_at, lot->start_price, lot->step, lot->duration);
    }
    for (int i = 0; i < a->participant_count; ++i) {
        const Participant* p = &a->participants[i];
        append(snapshot, "Участник %d: начальный бюджет %d, потрачено %d, остаток %d, резерв %d; "
               "стратегия %d, задержка %d, отказ %d.\n", i + 1, p->initial_budget,
               p->initial_budget - p->budget, p->budget, p->reserved,
               p->strategy, p->delay, p->refuses);
    }
    append(snapshot, "Ставки: принято %d, отклонено %d. Продлений %d, отказов %d. Выручка %lld.\n",
           a->auctioneer.accepted, a->auctioneer.rejected, a->auctioneer.extensions,
           a->auctioneer.refusals, a->auctioneer.revenue);
    append(snapshot, "=== КОНЕЦ СНИМКА; далее события в реальном времени ===\n\n");
}

static size_t complete_lines(const char* data, size_t length) {
    // По возможности заканчиваем порцию на границе строки, в том числе для UTF-8.
    for (size_t end = length; end > 0; --end) {
        if (data[end - 1] == '\n') return end;
    }
    return length;
}

static void render_observation(const Auction* a, Client* c, Text* reply) {
    if (c->snapshot_sent < c->snapshot_size) {
        size_t length = c->snapshot_size - c->snapshot_sent;
        if (length > LOG_CHUNK_SIZE) length = LOG_CHUNK_SIZE;
        const char* start = c->snapshot + c->snapshot_sent;
        length = complete_lines(start, length);
        append(reply, "TEXT\n%.*s", (int)length, start);
        c->snapshot_sent += length;
        return;
    }
    // pread не меняет позицию общего дескриптора журнала. У наблюдателей разные смещения.
    char chunk[LOG_CHUNK_SIZE];
    ssize_t length;
    do {
        length = pread(log_fd, chunk, sizeof(chunk), c->log_offset);
    } while (length < 0 && errno == EINTR);
    if (length < 0) append(reply, "ERROR Не удалось прочитать журнал аукциона.");
    else if (length == 0 && a->stopped) append(reply, "DONE %d", status(a));
    else {
        length = (ssize_t)complete_lines(chunk, (size_t)length);
        append(reply, "TEXT\n%.*s", (int)length, chunk);
        c->log_offset += length;
    }
}

static Client* join_client(Auction* a, const struct sockaddr_in* peer, Client* slot, char** fields,
                           int count, Text* reply) {
    if (count != 3 || strcmp(fields[0], "JOIN")) goto invalid;
    int role = parse_number(fields[1], PARTICIPANT, OBSERVER);
    int limit = role == PARTICIPANT ? a->participant_count : role == LOT_CLIENT ? a->lot_count : 0;
    int index = parse_number(fields[2], role == OBSERVER ? 0 : 1, limit);
    if (role < 0 || index < 0) goto invalid;
    if (a->stopped && role != OBSERVER) {
        append(reply, "DONE %d", status(a));
        return NULL;
    }
    Client* free_slot = NULL;
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        Client* c = &clients[i];
        if (c->role == NO_ROLE && (!free_slot || c->last_seen < free_slot->last_seen)) free_slot = c;
        if (role != OBSERVER && c->role == (Role)role && c->index == index - 1) {
            append(reply, "ERROR Этот номер уже подключён.");
            return NULL;
        }
    }
    Client* c = slot ? slot : free_slot;
    if (!c) {
        append(reply, "ERROR Достигнут предел числа клиентов.");
        return NULL;
    }
    *c = (Client){.peer = *peer, .role = (Role)role, .index = index - 1,
                  .last_seen = monotonic_ms()};
    if (c->role == OBSERVER) {
        message(a, "Подключение: наблюдатель.\n");
        c->log_offset = lseek(log_fd, 0, SEEK_CUR);
        Text snapshot = {.data = c->snapshot, .capacity = sizeof(c->snapshot)};
        render_snapshot(a, &snapshot);
        if (c->log_offset < 0 || snapshot.size == snapshot.capacity) {
            append(reply, "ERROR Не удалось подготовить снимок аукциона.");
            disconnect_client(a, c);
            return NULL;
        }
        c->snapshot_size = snapshot.size;
        render_observation(a, c, reply);
    } else {
        ++a->connected;
        message(a, "Подключение: %s %d.\n", worker_name(c->role), index);
        render_state(a, c, reply);
    }
    return c;
invalid:
    append(reply, "ERROR Некорректная команда, роль или номер.");
    return NULL;
}

static int worker_command(Auction* a, const Client* c, char** fields, int count) {
    if (count == 1 && !strcmp(fields[0], "VIEW")) return 0;
    if (!a->started) return -1;
    if (c->role == LOT_CLIENT) {
        if (count != 2 || strcmp(fields[0], "CLOSE")) return -1;
        int round = parse_number(fields[1], 1, INT_MAX);
        if (round < 0) return -1;
        Lot* lot = &a->lots[c->index];
        if (!a->paused && lot->state == OPEN && lot->round == round && a->now >= lot->closes_at)
            close_lot(a, c->index);
        return 0;
    }
    Participant* p = &a->participants[c->index];
    if (count == 4 && !strcmp(fields[0], "PLAN")) {
        int lot = parse_number(fields[1], 1, a->lot_count);
        int amount = parse_number(fields[2], 0, INT_MAX);
        int round = parse_number(fields[3], 1, INT_MAX);
        if (lot < 0 || amount < 0 || round < 0) return -1;
        if (p->bid.lot < 0) {
            // Подготовленная ставка живёт в модели и переживает отключение клиента.
            p->bid = (Bid){.lot = lot - 1, .amount = amount, .round = round, .due = a->now + p->delay};
            message(a, "Подготовка ставки: участник %d, лот %d, сумма %d, поступит t=%lld.\n",
                    c->index + 1, lot, amount, p->bid.due);
        }
        return 0;
    }
    if (count == 1 && !strcmp(fields[0], "BID")) {
        if (!a->paused && p->bid.lot >= 0 && a->now >= p->bid.due) receive_bid(a, c->index);
        return 0;
    }
    return -1;
}

static Client* find_client(const struct sockaddr_in* peer) {
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        Client* c = &clients[i];
        if (c->last_request && c->peer.sin_port == peer->sin_port &&
            c->peer.sin_addr.s_addr == peer->sin_addr.s_addr)
            return c;
    }
    return NULL;
}

static int split_command(char* command, char** fields, int capacity) {
    char* cursor;
    int count = 0;
    for (char* word = strtok_r(command, " \t", &cursor); word;
         word = strtok_r(NULL, " \t", &cursor)) {
        if (count == capacity) return -1;
        fields[count++] = word;
    }
    return count;
}

static void handle_request(Auction* a, int fd, const struct sockaddr_in* peer, char* command) {
    long long number = net_request_number(&command);
    if (number < 0) return;
    Client* c = find_client(peer);
    if (c && c->role == NO_ROLE) {
        if (number <= c->last_request && monotonic_ms() - c->last_seen < PEER_TIMEOUT_MS) return;
    } else if (c) {
        if (number < c->last_request) return;  // Старая датаграмма после более нового запроса.
        c->last_seen = monotonic_ms();
        if (number == c->last_request) {
            send_reply(fd, peer, c->reply, c->reply_size);
            return;
        }
    }
    if (!strcmp(command, "BYE")) {
        if (c && c->role != NO_ROLE) {
            c->last_request = number;
            disconnect_client(a, c);
        }
        return;
    }

    char* fields[4];
    int count = split_command(command, fields, 4);
    char packet[DATAGRAM_SIZE + 1];
    Text reply = {.data = packet, .capacity = sizeof(packet)};
    append(&reply, "%lld ", number);
    size_t prefix = reply.size;
    if (!c || c->role == NO_ROLE) {
        c = join_client(a, peer, c, fields, count, &reply);
    } else if (c->role == OBSERVER) {
        if (count == 1 && !strcmp(fields[0], "WATCH")) render_observation(a, c, &reply);
        else append(&reply, "ERROR Некорректная команда наблюдателя.");
    } else if (a->stopped) {
        append(&reply, "DONE %d", status(a));
    } else if (worker_command(a, c, fields, count) == 0) {
        render_state(a, c, &reply);
    } else {
        append(&reply, "ERROR Некорректная команда рабочего.");
    }
    if (reply.size == reply.capacity) {
        reply.size = prefix;
        append(&reply, "ERROR Ответ превышает размер датаграммы.");
    }
    if (c) {
        // Повтор отправляет тот же ответ, не применяя команду и не сдвигая позицию чтения.
        c->last_request = number;
        c->reply_size = reply.size;
        memcpy(c->reply, packet, reply.size);
    }
    send_reply(fd, peer, packet, reply.size);
}

int server_run(Auction* a, int fd, int wait_seconds) {
    auction_intro(a);
    message(a, "Ожидание процессов: нужно %d, предел %d с.\n",
            a->participant_count + a->lot_count, wait_seconds);
    AuctionClock clock = {.start_limit = monotonic_ms() + wait_seconds * 1000LL, .last_logged = -1};
    long long finish_limit = 0;
    for (;;) {
        char packet[DATAGRAM_SIZE + 1];
        struct sockaddr_in peer;
        ssize_t received = net_receive(fd, packet, &peer);
        int socket_failed = received < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                            errno != EINTR && errno != ECONNREFUSED;
        if (socket_failed) {
            perror("recvfrom");
            a->failed = 1;
        }

        long long now = monotonic_ms();
        int active_clients = 0;
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            Client* c = &clients[i];
            if (c->role == NO_ROLE) continue;
            if (!a->stopped && now - c->last_seen >= PEER_TIMEOUT_MS) disconnect_client(a, c);
            else ++active_clients;
        }
        // Обновляем время перед каждой командой, в том числе при длинной очереди датаграмм.
        advance_auction(a, &clock);
        if (a->stopped && !finish_limit) {
            summary(a);
            finish_limit = monotonic_ms() + FINISH_TIMEOUT_MS;
        }
        if (socket_failed || (finish_limit && (!active_clients || now >= finish_limit))) break;

        if (received > 0) {
            handle_request(a, fd, &peer, packet);
            continue;
        }
        long long remaining = a->started && !a->paused && !a->stopped
                                  ? clock.next_tick - monotonic_ms() : 50;
        int timeout = remaining < 1 ? 1 : remaining > 50 ? 50 : (int)remaining;
        struct pollfd descriptor = {.fd = fd, .events = POLLIN};
        if (poll(&descriptor, 1, timeout) < 0 && errno != EINTR) {
            perror("poll");
            if (a->stopped) break;
            a->failed = 1;
        }
    }
    return status(a);
}
