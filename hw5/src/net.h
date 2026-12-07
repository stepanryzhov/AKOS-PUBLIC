#ifndef NET_H
#define NET_H

#include <netinet/in.h>
#include <sys/types.h>

#include "auction.h"

#define DATAGRAM_SIZE 1200
#define PEER_TIMEOUT_MS 5000

typedef enum { NO_ROLE, PARTICIPANT, LOT_CLIENT, OBSERVER } Role;

// Одна датаграмма содержит номер запроса и целую команду или ответ.
int net_bind(const char* address, int port);
int net_connect(const char* address, int port);
ssize_t net_receive(int fd, char* packet, struct sockaddr_in* peer);
long long net_request_number(char** packet);
char* net_request(int fd, long long number, const char* command, char* reply);
void net_leave(int fd, long long number);
const char* lot_state_name(LotState state);
int server_run(Auction* auction, int fd, int wait_seconds);

#endif
