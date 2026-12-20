// Exercise the guest-visible, host-order UDP port without broadcasting on a real LAN.
#include <winsock2.h>
#include "common/types.h"

static bool exchange(SOCKET host, SOCKET peer, u16 port) {
    sockaddr_in server = {};
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    server.sin_port = htons(port);
    DWORD timeout = 1000;
    if (setsockopt(host, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout)) ||
        setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout)) ||
        bind(host, (sockaddr*)&server, sizeof(server)) ||
        connect(peer, (sockaddr*)&server, sizeof(server)))
        return false;

    sockaddr_in sender = {};
    int size = sizeof(sender);
    char data[8];
    return send(peer, "ping", 4, 0) == 4 &&
           recvfrom(host, data, sizeof(data), 0, (sockaddr*)&sender, &size) == 4 &&
           sender.sin_addr.s_addr == server.sin_addr.s_addr && !memcmp(data, "ping", 4) &&
           sendto(host, "pong", 4, 0, (sockaddr*)&sender, size) == 4 &&
           recv(peer, data, sizeof(data), 0) == 4 && !memcmp(data, "pong", 4);
}

bool test_local_datagrams(u16 port) {
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data))
        return false;
    SOCKET host = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKET peer = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    bool ok = host != INVALID_SOCKET && peer != INVALID_SOCKET && exchange(host, peer, port);
    if (peer != INVALID_SOCKET)
        closesocket(peer);
    if (host != INVALID_SOCKET)
        closesocket(host);
    WSACleanup();
    return ok;
}
