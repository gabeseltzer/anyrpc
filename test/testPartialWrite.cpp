// Regression test for the partial-write fix in Connection::WriteResponse().
//
// Before the fix, WriteResponse() treated TcpSocket::Send() returning
// false as fatal. Because Socket::timeout_ defaults to 0 on server-side
// connections, Send() returns false the instant the kernel send buffer
// fills, so any response larger than the kernel send buffer + receiver
// window was silently truncated and the connection was torn down.
//
// To make the bug fire deterministically on loopback (where TCP would
// otherwise autotune buffers up to several MB and hide the problem)
// without touching system-wide sysctls, the test subclasses
// JsonHttpServer and clamps SO_SNDBUF on each accepted fd before any
// data is queued. Combined with a small SO_RCVBUF on the client, total
// in-flight buffer is a few KB, so a 700 KB response cannot fit and the
// server's send() reliably hits EAGAIN.

#include "anyrpc/anyrpc.h"
#include "anyrpc/internal/time.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <sstream>
#include <string>
#include <thread>

#if defined(ANYRPC_THREADING) && defined(ANYRPC_INCLUDE_JSON)

using namespace anyrpc;

namespace {

const int kPort = 9100;
const char* kAddr = "127.0.0.1";

void Echo(Value& params, Value& result)
{
    result = params;
}

ssize_t SendAll(int fd, const char* buf, size_t len)
{
    size_t total = 0;
    while (total < len)
    {
        ssize_t n = ::send(fd, buf + total, len - total, 0);
        if (n < 0) return n;
        total += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(total);
}

size_t ParseContentLength(const std::string& response, size_t headerEnd)
{
    // HTTP header names are case-insensitive; anyrpc writes "Content-length".
    static const char* kPrefixes[] = { "Content-Length: ", "Content-length: " };
    for (const char* key : kPrefixes)
    {
        size_t pos = response.find(key);
        if (pos != std::string::npos && pos < headerEnd)
        {
            size_t klen = std::strlen(key);
            size_t end = response.find("\r\n", pos);
            return std::stoul(response.substr(pos + klen, end - pos - klen));
        }
    }
    return 0;
}

// JsonHttpServer subclass that clamps SO_SNDBUF on every accepted fd.
// Linux doubles the requested value internally; 4096 yields an effective
// 8 KB send buffer, well below any 700 KB response.
class SmallSendBufServer : public JsonHttpServer
{
protected:
    Connection* CreateConnection(SOCKET fd) override
    {
        int sndbuf = 4096;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        return JsonHttpServer::CreateConnection(fd);
    }
};

} // namespace

TEST(PartialWrite, ServerResumesAfterEAGAIN)
{
    SmallSendBufServer server;
    server.BindAndListen(kPort);
    server.GetMethodManager()->AddFunction(&Echo, "echo", "echo params");
    server.StartThread();
    MilliSleep(50);

    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(sock, 0) << "socket(): " << std::strerror(errno);

    int rcvbuf = 4096;
    ASSERT_EQ(::setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)), 0);
    int clamp = 4096;
    ::setsockopt(sock, IPPROTO_TCP, TCP_WINDOW_CLAMP, &clamp, sizeof(clamp));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = inet_addr(kAddr);
    ASSERT_EQ(::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0)
        << "connect(): " << std::strerror(errno);

    const size_t payloadSize = 700000;
    std::string payload(payloadSize, 'x');
    std::ostringstream body;
    body << R"({"jsonrpc":"2.0","id":1,"method":"echo","params":[")"
         << payload << R"("]})";
    std::string bodyStr = body.str();

    std::ostringstream req;
    req << "POST / HTTP/1.1\r\n"
        << "Host: " << kAddr << "\r\n"
        << "Content-Type: application/json-rpc\r\n"
        << "Content-Length: " << bodyStr.size() << "\r\n"
        << "\r\n"
        << bodyStr;
    std::string reqStr = req.str();

    ASSERT_EQ(SendAll(sock, reqStr.data(), reqStr.size()),
              static_cast<ssize_t>(reqStr.size()))
        << "send(): " << std::strerror(errno);

    // Stall the read side. The server processes the request and starts
    // writing the response; once the kernel send buffer fills, send()
    // returns EAGAIN. The pre-fix code closes the fd here.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    timeval tv{ 5, 0 };
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string response;
    response.reserve(bodyStr.size() + 1024);
    char buf[8192];
    while (true)
    {
        ssize_t n = ::recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) break;
        response.append(buf, n);
        size_t sep = response.find("\r\n\r\n");
        if (sep != std::string::npos)
        {
            size_t cl = ParseContentLength(response, sep);
            if (cl > 0 && response.size() >= sep + 4 + cl) break;
        }
    }
    ::close(sock);
    server.StopThread();

    size_t sep = response.find("\r\n\r\n");
    ASSERT_NE(sep, std::string::npos) << "no header terminator in response";
    size_t contentLength = ParseContentLength(response, sep);
    ASSERT_GT(contentLength, 0u) << "no Content-Length header";
    size_t bodyBytes = response.size() - (sep + 4);
    EXPECT_EQ(bodyBytes, contentLength)
        << "truncated response: got " << bodyBytes << " body bytes, "
        << "header advertised " << contentLength;
    EXPECT_NE(response.find(payload), std::string::npos)
        << "response did not contain echoed payload";
}

#endif // ANYRPC_THREADING && ANYRPC_INCLUDE_JSON
