//code
#include <arpa/inet.h>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <pthread.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static const char* STUDENT_ID = "512217";

struct ClientTask {
    int client_fd;
    std::string client_ip;
    uint16_t client_port;
    std::string doc_root;
};

static bool send_all(int fd, const void* data, size_t len) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t total_sent = 0;
    while (total_sent < len) {
        ssize_t n = send(fd, ptr + total_sent, len - total_sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        total_sent += static_cast<size_t>(n);
    }
    return true;
}

static std::string get_content_type(const std::string& path) {
    auto dot = path.rfind('.');
    if (dot == std::string::npos) {
        return "application/octet-stream";
    }
    std::string ext = path.substr(dot);
    if (ext == ".html") return "text/html";
    if (ext == ".txt") return "text/plain";
    return "application/octet-stream";
}

static std::string build_error_html(int code, const std::string& reason, const std::string& detail) {
    std::ostringstream oss;
    oss << "<!DOCTYPE html><html><head><title>" << code << " " << reason
        << "</title></head><body><h1>" << code << " " << reason
        << "</h1><p>" << detail << "</p></body></html>\r\n";
    return oss.str();
}

static void send_response(int fd,
                          int status_code,
                          const std::string& reason_phrase,
                          const std::string& content_type,
                          size_t content_length,
                          const std::string& body_prefix,
                          int file_fd) {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status_code << " " << reason_phrase << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << content_length << "\r\n"
        << "Connection: close\r\n"
        << "X-Student-ID: " << STUDENT_ID << "\r\n"
        << "\r\n";

    std::string headers = hdr.str();
    if (!send_all(fd, headers.data(), headers.size())) return;

    if (!body_prefix.empty()) {
        if (!send_all(fd, body_prefix.data(), body_prefix.size())) return;
    }

    if (file_fd >= 0 && content_length > 0) {
        char buf[65536];
        size_t remaining = content_length;
        while (remaining > 0) {
            size_t to_read = remaining < sizeof(buf) ? remaining : sizeof(buf);
            ssize_t r = read(file_fd, buf, to_read);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;
            if (!send_all(fd, buf, static_cast<size_t>(r))) break;
            remaining -= static_cast<size_t>(r);
        }
    }
}

static std::string trim_cr(const std::string& s) {
    if (!s.empty() && s.back() == '\r') {
        return s.substr(0, s.size() - 1);
    }
    return s;
}

static void* handle_client(void* arg) {
    ClientTask* task = static_cast<ClientTask*>(arg);
    int fd = task->client_fd;
    std::string doc_root = task->doc_root;
    std::string ip = task->client_ip;
    uint16_t port = task->client_port;
    delete task;

    std::string buffer;
    char recv_buf[4096];
    bool headers_complete = false;

    while (!headers_complete) {
        ssize_t n = recv(fd, recv_buf, sizeof(recv_buf), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return nullptr;
        }
        if (n == 0) {
            // Client closed connection before sending a full request
            close(fd);
            return nullptr;
        }
        buffer.append(recv_buf, static_cast<size_t>(n));
        if (buffer.find("\r\n\r\n") != std::string::npos) {
            headers_complete = true;
        }
    }

    size_t header_end = buffer.find("\r\n\r\n");
    std::string header_block = buffer.substr(0, header_end);
    size_t first_line_end = header_block.find("\r\n");
    std::string req_line = trim_cr(first_line_end == std::string::npos
                                       ? header_block
                                       : header_block.substr(0, first_line_end));

    std::cout << ip << ":" << port << " " << req_line << std::endl;

    // Split request line into strictly 3 parts: method, path, version
    std::istringstream iss(req_line);
    std::string method, raw_path, version, extra;
    if (!(iss >> method >> raw_path >> version) || (iss >> extra)) {
        std::string body = build_error_html(400, "Bad Request", "Malformed HTTP request line.");
        send_response(fd, 400, "Bad Request", "text/html", body.size(), body, -1);
        close(fd);
        return nullptr;
    }

    if (version.rfind("HTTP/", 0) != 0) {
        std::string body = build_error_html(400, "Bad Request", "Invalid HTTP version.");
        send_response(fd, 400, "Bad Request", "text/html", body.size(), body, -1);
        close(fd);
        return nullptr;
    }

    if (method != "GET") {
        std::string body = build_error_html(501, "Not Implemented", "Only GET is supported.");
        send_response(fd, 501, "Not Implemented", "text/html", body.size(), body, -1);
        close(fd);
        return nullptr;
    }

    // Strip query string if present
    auto qpos = raw_path.find('?');
    std::string path = (qpos == std::string::npos) ? raw_path : raw_path.substr(0, qpos);
    if (path == "/") {
        path = "/one.html";
    }

    // Prevent simple path traversal outside document root
    if (path.empty() || path[0] != '/' || path.find("..") != std::string::npos) {
        std::string body = build_error_html(404, "Not Found", "Requested file not found.");
        send_response(fd, 404, "Not Found", "text/html", body.size(), body, -1);
        close(fd);
        return nullptr;
    }

    std::string full_path = doc_root;
    if (!full_path.empty() && full_path.back() == '/') {
        full_path.pop_back();
    }
    full_path += path;

    struct stat st {};
    if (stat(full_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        std::string body = build_error_html(404, "Not Found", "Requested file does not exist.");
        send_response(fd, 404, "Not Found", "text/html", body.size(), body, -1);
        close(fd);
        return nullptr;
    }

    int file_fd = open(full_path.c_str(), O_RDONLY);
    if (file_fd < 0) {
        std::string body = build_error_html(404, "Not Found", "Unable to open requested file.");
        send_response(fd, 404, "Not Found", "text/html", body.size(), body, -1);
        close(fd);
        return nullptr;
    }

    std::string ctype = get_content_type(full_path);
    size_t file_size = static_cast<size_t>(st.st_size);
    send_response(fd, 200, "OK", ctype, file_size, "", file_fd);

    close(file_fd);
    close(fd);
    return nullptr;
}

int main(int argc, char* argv[]) 
{
    if (argc != 3) {
        std::cerr << "Usage: " << argv[0] << " <port> <document_root>" << std::endl;
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    int port = std::atoi(argv[1]);
    if (port <= 0 || port > 65535) {
        std::cerr << "Invalid port number." << std::endl;
        return 1;
    }
    std::string doc_root = argv[2];

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt");
        close(server_fd);
        return 1;
    }

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if (bind(server_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, 64) < 0) {
        perror("listen");
        close(server_fd);
        return 1;
    }

    std::cout << "Server listening on port " << port << " serving " << doc_root << std::endl;

    while (true) {
        sockaddr_in client_addr {};
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }

        char ip_str[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &client_addr.sin_addr, ip_str, sizeof(ip_str));
        uint16_t client_port = ntohs(client_addr.sin_port);

        ClientTask* task = new ClientTask{client_fd, std::string(ip_str), client_port, doc_root};
        pthread_t tid;
        if (pthread_create(&tid, nullptr, handle_client, task) != 0) {
            perror("pthread_create");
            delete task;
            close(client_fd);
            continue;
        }
        pthread_detach(tid);
    }

    close(server_fd);
    return 0;
}

