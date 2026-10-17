// tb - command line client for tbd. Sends its arguments, prints the reply.
//   tb <command> [args]      one command (tb help lists them)
//   tb "cmd ; cmd"           several commands, applied atomically
//   tb - < script.tb         commands from stdin, applied atomically
#include <cstring>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char** argv) {
    std::string msg = std::filesystem::current_path().string() + '\0';
    if (argc == 2 && std::string(argv[1]) == "-") {
        msg += std::string(std::istreambuf_iterator<char>(std::cin), {}) + '\0';
    } else {
        for (int i = 1; i < argc; i++) msg += std::string(argv[i]) + '\0';
    }

    std::string root = std::filesystem::canonical("/proc/self/exe").parent_path().parent_path();
    const char* env = getenv("TB_SOCKET");
    std::string sock = env ? env : root + "/.tb.sock";

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock.c_str(), sizeof addr.sun_path - 1);
    if (connect(fd, (sockaddr*)&addr, sizeof addr) != 0) {
        std::cerr << "tb: cannot connect to " << sock << ": " << strerror(errno) << " (is tbd running?)\n";
        return 2;
    }
    for (size_t off = 0; off < msg.size();) {
        ssize_t w = write(fd, msg.data() + off, msg.size() - off);
        if (w <= 0) return 2;
        off += w;
    }
    shutdown(fd, SHUT_WR);

    std::string reply;
    char buf[4096];
    for (ssize_t r; (r = read(fd, buf, sizeof buf)) > 0;) reply.append(buf, r);
    close(fd);
    if (reply.empty()) {
        std::cerr << "tb: no reply\n";
        return 2;
    }
    bool ok = reply[0] == '0';
    (ok ? std::cout : std::cerr) << reply.substr(1);
    return ok ? 0 : 1;
}
