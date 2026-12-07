#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net.h"

#define RETRY_MS 100

static int socket_address(const char* text, int port, struct sockaddr_in* address) {
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons((unsigned short)port)};
    if (inet_pton(AF_INET, text, &address->sin_addr) == 1) return 0;
    errno = EINVAL;
    return -1;
}

static int nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int open_socket(const char* text, int port, int server) {
    struct sockaddr_in address;
    if (socket_address(text, port, &address) < 0) return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    // У клиента connect задаёт адрес сервера и фильтрует входящие датаграммы.
    int result = server ? bind(fd, (struct sockaddr*)&address, sizeof(address))
                        : connect(fd, (struct sockaddr*)&address, sizeof(address));
    if (result == 0 && nonblocking(fd) == 0) return fd;
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int net_bind(const char* address, int port) {
    return open_socket(address, port, 1);
}

int net_connect(const char* address, int port) {
    return open_socket(address, port, 0);
}

ssize_t net_receive(int fd, char* packet, struct sockaddr_in* peer) {
    socklen_t peer_size = sizeof(*peer);
    // Дополнительный байт позволяет отличить слишком длинную датаграмму от допустимой.
    ssize_t size = recvfrom(fd, packet, DATAGRAM_SIZE + 1, 0,
                            (struct sockaddr*)peer, peer ? &peer_size : NULL);
    if (size <= 0) return size;
    if (size > DATAGRAM_SIZE || memchr(packet, '\0', (size_t)size)) return 0;
    packet[size] = '\0';
    return size;
}

long long net_request_number(char** packet) {
    if (**packet < '0' || **packet > '9') return -1;
    char* end;
    errno = 0;
    long long number = strtoll(*packet, &end, 10);
    if (errno || number < 1 || *end != ' ') return -1;
    *packet = end + 1;
    return number;
}

static int retry_udp(void) {
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNREFUSED;
}

char* net_request(int fd, long long number, const char* command, char* reply) {
    char packet[DATAGRAM_SIZE + 1];
    int size = snprintf(packet, sizeof(packet), "%lld %s", number, command);
    if (size < 0 || size > DATAGRAM_SIZE) {
        errno = EMSGSIZE;
        return NULL;
    }
    long long started = monotonic_ms();
    long long deadline = started + PEER_TIMEOUT_MS;
    long long send_at = started;
    while (!interrupted) {
        long long now = monotonic_ms();
        if (now >= deadline) break;
        if (now >= send_at) {
            if (send(fd, packet, (size_t)size, 0) < 0 && !retry_udp()) return NULL;
            send_at = now + RETRY_MS;
        }
        struct pollfd descriptor = {.fd = fd, .events = POLLIN};
        long long wake_at = send_at < deadline ? send_at : deadline;
        int ready = poll(&descriptor, 1, (int)(wake_at - now));
        if (ready < 0 && errno != EINTR) return NULL;
        if (ready <= 0) continue;
        ssize_t received = net_receive(fd, reply, NULL);
        if (received < 0 && !retry_udp()) return NULL;
        if (received > 0) {
            char* payload = reply;
            if (net_request_number(&payload) == number) return payload;
        }
    }
    errno = interrupted ? EINTR : ETIMEDOUT;
    return NULL;
}

void net_leave(int fd, long long number) {
    char packet[64];
    int length = snprintf(packet, sizeof(packet), "%lld BYE", number);
    // BYE также подтверждает получение DONE. При потере сервер очистит запись по таймеру.
    for (int i = 0; i < 3; ++i) send(fd, packet, (size_t)length, 0);
}

const char* lot_state_name(LotState state) {
    switch (state) {
        case WAITING: return "ожидает";
        case OPEN: return "открыт";
        case SOLD: return "продан";
        case UNSOLD: return "не продан";
        case CANCELLED: return "отменён";
    }
    return "неизвестно";
}
