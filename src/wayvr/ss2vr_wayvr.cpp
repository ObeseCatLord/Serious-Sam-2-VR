// ss2vr-wayvr: shows or hides WayVR's keyboard overlay ("kbd") for a focused text
// field in the game. A native Linux program: the headset host (a Wine process)
// starts it with CreateProcess, since Wine's own sockets cannot reach WayVR's IPC
// socket in the abstract namespace. Its answer goes to a status file (one line):
//   shown <protocol> | hidden <protocol>  the request was sent
//   old <protocol>     WayVR answered, but its protocol cannot show one overlay
//   refused <reason>   WayVR refused the handshake
//   none               no WayVR is running
// Usage: ss2vr-wayvr show|hide <status file>
#include "common/text_entry.hpp"
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace te = ss2vr::text_entry;
namespace {
int connectWayvr() {
    const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const size_t n = std::strlen(te::WayvrSocketName);
    std::memcpy(address.sun_path + 1, te::WayvrSocketName, n); // Abstract: a leading NUL.
    if (connect(s, reinterpret_cast<sockaddr *>(&address), socklen_t(offsetof(sockaddr_un, sun_path) + 1 + n))) {
        close(s);
        return -1;
    }
    return s;
}
bool sendAll(int s, const std::string &data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = send(s, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += size_t(n);
    }
    return true;
}
bool receiveAll(int s, char *out, size_t bytes, int timeoutMs) {
    size_t got = 0;
    while (got < bytes) {
        pollfd p{s, POLLIN, 0};
        if (poll(&p, 1, timeoutMs) <= 0) return false;
        const ssize_t n = recv(s, out + got, bytes - got, 0);
        if (n <= 0) return false;
        got += size_t(n);
    }
    return true;
}
// One packet from WayVR (its first answer to a handshake), or "" on silence/close.
std::string receivePacket(int s) {
    unsigned char header[4];
    if (!receiveAll(s, reinterpret_cast<char *>(header), 4, 1500)) return {};
    const uint32_t length = uint32_t(header[0]) << 24 | uint32_t(header[1]) << 16 | uint32_t(header[2]) << 8 | header[3];
    if (length > 65536) return {};
    std::string body(length, '\0');
    return receiveAll(s, body.data(), length, 1500) ? body : std::string();
}
void answer(const char *file, const std::string &line) {
    std::printf("%s\n", line.c_str());
    if (!file) return;
    if (FILE *f = std::fopen(file, "wb")) {
        std::fprintf(f, "%s\n", line.c_str());
        std::fclose(f);
    }
}
} // namespace

int main(int argc, char **argv) {
    if (argc < 2 || (std::strcmp(argv[1], "show") && std::strcmp(argv[1], "hide"))) {
        std::fprintf(stderr, "usage: ss2vr-wayvr show|hide [status file]\n");
        return 2;
    }
    const bool show = !std::strcmp(argv[1], "show");
    const char *status = argc > 2 ? argv[2] : nullptr;
    std::string refusal;
    // A server accepts only its own protocol version; each try is a new connection.
    for (const unsigned version : {te::WayvrProtocolCurrent, te::WayvrProtocolOld}) {
        const int s = connectWayvr();
        if (s < 0) { answer(status, "none"); return 1; }
        if (!sendAll(s, te::wayvrFrame(te::wayvrHandshake(version, "SS2VR")))) { close(s); answer(status, "none"); return 1; }
        const std::string reply = receivePacket(s);
        const te::WayvrReply verdict = te::wayvrReply(reply);
        if (verdict == te::WayvrReply::Accepted) {
            if (version != te::WayvrProtocolCurrent) {
                close(s);
                answer(status, "old " + std::to_string(version));
                return 1;
            }
            const bool sent = sendAll(s, te::wayvrFrame(te::wayvrSetVisible("kbd", show)));
            usleep(150000); // Let WayVR read the request before the connection closes.
            close(s);
            answer(status, sent ? std::string(show ? "shown " : "hidden ") + std::to_string(version) : "none");
            return sent ? 0 : 1;
        }
        close(s);
        refusal = reply.empty() ? "no answer" : reply.substr(0, 160);
    }
    for (char &c : refusal) if (c == '\n' || c == '\r') c = ' ';
    answer(status, "refused " + refusal);
    return 1;
}
