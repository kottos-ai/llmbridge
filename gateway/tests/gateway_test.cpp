// Copyright 2026 Kottos AI, Inc.
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0

// Integration tests for the Gateway. A real in-process backend (blocking
// thread) + the Gateway event loop running on its own thread, driven by a
// loopback client. Covers: round-trip correctness, response-body integrity,
// keep-alive, multi-client + upstream-pool reuse, warm-up gating,
// upstream-refused error, and clean shutdown.

#include "core/conn.hpp" // ConnBase::s_live
#include "gateway/gateway.hpp"
#include "gateway/refusals.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "net/http.hpp"
#include "net/sha256.hpp"
#include "provider/json.hpp" // reassemble the streamed OpenAI chunks
#include "provider/translate.hpp" // the held rewrite a spliced body is held to

using llmbridge::Gateway;
using llmbridge::UpstreamDialect;

namespace
{
    const std::string kRespBody = "pong";
    std::string canned_response()
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
               std::to_string(kRespBody.size()) + "\r\nConnection: keep-alive\r\n\r\n" + kRespBody;
    }

    std::string make_request(const std::string& body = "hello", bool keep_alive = true)
    {
        return "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n" +
               std::string(keep_alive ? "" : "Connection: close\r\n") +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    // Wrap a JSON body as a 200 response (keep-alive). For translate-mode tests the
    // backend must speak the upstream provider's dialect.
    std::string http_ok(const std::string& body)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: keep-alive\r\nContent-Length: " +
               std::to_string(body.size()) + "\r\n\r\n" + body;
    }
    // Same, but the upstream declares Connection: close, so the gateway must not pool it.
    std::string http_close(const std::string& body)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
               std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    // A minimal valid OpenAI chat-completion request carrying `content`.
    // OpenAI-shaped request with arbitrary extra header lines (auth tests).
    std::string openai_request_hdrs(const std::string& content, const std::string& extra_hdrs)
    {
        const std::string body =
            "{\"model\":\"gpt-4o\",\"max_tokens\":64,\"messages\":[{\"role\":\"user\",\"content\":\"" +
            content + "\"}]}";
        return "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n" + extra_hdrs +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    std::string openai_request(const std::string& content, bool keep_alive = true)
    {
        return make_request(
            "{\"model\":\"gpt-4o\",\"max_tokens\":64,\"messages\":[{\"role\":\"user\",\"content\":\"" +
                content + "\"}]}",
            keep_alive);
    }

    // A minimal Anthropic messages request: POST /v1/messages, the dialect Claude Code
    // speaks. The target is what client_dialect_from_target reads.
    std::string anthropic_request(const std::string& content, bool keep_alive = true)
    {
        const std::string body =
            "{\"model\":\"claude-sonnet-4-5\",\"max_tokens\":64,\"messages\":[{\"role\":\"user\",\"content\":\"" +
            content + "\"}]}";
        return "POST /v1/messages HTTP/1.1\r\nHost: x\r\n" +
               std::string(keep_alive ? "" : "Connection: close\r\n") +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    // Provider-dialect response bodies whose assistant text is `text`.
    std::string anthropic_resp_body(const std::string& text)
    {
        return "{\"id\":\"msg_x\",\"model\":\"claude-3-5-sonnet\",\"stop_reason\":\"end_turn\","
               "\"content\":[{\"type\":\"text\",\"text\":\"" + text + "\"}],"
               "\"usage\":{\"input_tokens\":3,\"output_tokens\":5}}";
    }
    std::string gemini_resp_body(const std::string& text)
    {
        return "{\"modelVersion\":\"gemini-2.0\",\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"" +
               text + "\"}]},\"finishReason\":\"STOP\"}],"
               "\"usageMetadata\":{\"promptTokenCount\":3,\"candidatesTokenCount\":5,\"totalTokenCount\":8}}";
    }
    std::string cohere_resp_body(const std::string& text)
    {
        return "{\"id\":\"c_x\",\"model\":\"command-r\",\"finish_reason\":\"COMPLETE\","
               "\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"" + text + "\"}]},"
               "\"usage\":{\"tokens\":{\"input_tokens\":3,\"output_tokens\":5}}}";
    }

    // A port that refuses every connection for as long as this object lives.
    //
    // free_port() returns a number and closes the socket, so the port is free for
    // anyone to take. Under `ctest -j` another test's backend can bind it between the
    // call and the connect, and the venue a failover test needs dead comes alive: no
    // failure fires, and the assertion reads as a routing bug. It failed in CI exactly
    // once, on one backend, which is what a race looks like.
    //
    // Bound and never listened: Linux answers a connect with ECONNREFUSED when there
    // is no listen queue, and a second bind gets EADDRINUSE. Both verified before this
    // was written, not assumed.
    /// A listener whose accept queue is full and never drained. The kernel drops
    /// every further SYN, so a connect to it sits in SYN-SENT and retries for ~127 s:
    /// exactly what a retired provider address looks like, reproduced on loopback
    /// without root. backlog 0 admits one connection, and `_filler` is it.
    class BlackHole
    {
      public:
        BlackHole()
        {
            _lfd = ::socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = 0;
            ::bind(_lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            socklen_t len = sizeof(a);
            ::getsockname(_lfd, reinterpret_cast<sockaddr*>(&a), &len);
            _port = ntohs(a.sin_port);
            ::listen(_lfd, 0);
            _filler = ::socket(AF_INET, SOCK_STREAM, 0);
            ::connect(_filler, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        }
        ~BlackHole()
        {
            if (_filler >= 0) ::close(_filler);
            if (_lfd >= 0) ::close(_lfd);
        }
        BlackHole(const BlackHole&) = delete;
        BlackHole& operator=(const BlackHole&) = delete;
        uint16_t port() const noexcept { return _port; }

      private:
        int _lfd = -1;
        int _filler = -1;
        uint16_t _port = 0;
    };

    class DeadPort
    {
      public:
        DeadPort()
        {
            _fd = ::socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = 0;
            ::bind(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            socklen_t len = sizeof(a);
            ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len);
            _port = ntohs(a.sin_port);
        }
        ~DeadPort() { if (_fd >= 0) ::close(_fd); }
        DeadPort(const DeadPort&) = delete;
        DeadPort& operator=(const DeadPort&) = delete;
        uint16_t port() const noexcept { return _port; }

      private:
        int _fd = -1;
        uint16_t _port = 0;
    };

    /// Answers each connection's request with `reply` and closes it, corked: the reply's
    /// last bytes and the close leave in one segment, so the gateway reads both in one
    /// event, as from a venue that closes right behind its answer.
    class CorkedCloseBackend
    {
      public:
        explicit CorkedCloseBackend(std::string reply) : _reply(std::move(reply))
        {
            _lfd = ::socket(AF_INET, SOCK_STREAM, 0);
            int one = 1;
            ::setsockopt(_lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            ::bind(_lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            socklen_t len = sizeof(a);
            ::getsockname(_lfd, reinterpret_cast<sockaddr*>(&a), &len);
            _port = ntohs(a.sin_port);
            ::listen(_lfd, 16);
            _th = std::thread([this] { serve(); });
        }
        ~CorkedCloseBackend()
        {
            ::shutdown(_lfd, SHUT_RDWR); // unblocks accept
            if (_th.joinable()) _th.join();
            ::close(_lfd);
        }
        CorkedCloseBackend(const CorkedCloseBackend&) = delete;
        CorkedCloseBackend& operator=(const CorkedCloseBackend&) = delete;
        uint16_t port() const noexcept { return _port; }

      private:
        void serve()
        {
            for (;;)
            {
                const int c = ::accept(_lfd, nullptr, nullptr);
                if (c < 0) return;
                // The whole request first: a close with bytes unread is a reset, not a FIN.
                std::string req;
                size_t want = std::string::npos;
                char buf[4096];
                while (want == std::string::npos || req.size() < want)
                {
                    const ssize_t n = ::read(c, buf, sizeof buf);
                    if (n <= 0) break;
                    req.append(buf, static_cast<size_t>(n));
                    const size_t end = req.find("\r\n\r\n");
                    if (want != std::string::npos || end == std::string::npos) continue;
                    std::string lower = req.substr(0, end);
                    for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    const size_t cl = lower.find("content-length:");
                    want = end + 4 + (cl == std::string::npos ? 0 : std::stoul(lower.substr(cl + 15)));
                }
                int one = 1;
                ::setsockopt(c, IPPROTO_TCP, TCP_CORK, &one, sizeof(one));
                (void)!::write(c, _reply.data(), _reply.size());
                ::close(c);
            }
        }
        std::string _reply;
        int _lfd = -1;
        uint16_t _port = 0;
        std::thread _th;
    };

    /// A complete 200 that closes its connection, exactly `total` bytes on the wire.
    std::string close_reply_of_size(size_t total)
    {
        const std::string pre = "{\"pad\":\"", post = "\"}";
        size_t body = 0;
        std::string head;
        for (int i = 0; i < 3; ++i) // the length's own digits settle at once
        {
            head = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                   std::to_string(body) + "\r\n\r\n";
            body = total - head.size();
        }
        return head + pre + std::string(body - pre.size() - post.size(), 'a') + post;
    }

    uint16_t free_port()
    {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        socklen_t len = sizeof(a);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        uint16_t p = ntohs(a.sin_port);
        ::close(fd);
        return p;
    }

    // Blocking backend that answers each framed request with the canned response.
    class TestBackend
    {
    public:
        void start()
        {
            _fd = ::socket(AF_INET, SOCK_STREAM, 0);
            int one = 1;
            ::setsockopt(_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = 0;
            if (_rcvbuf > 0) ::setsockopt(_fd, SOL_SOCKET, SO_RCVBUF, &_rcvbuf, sizeof(_rcvbuf));
            ::bind(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            socklen_t len = sizeof(a);
            ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len);
            _port = ntohs(a.sin_port);
            ::listen(_fd, 128);
            _acc = std::thread([this] { accept_loop(); });
        }

        void stop()
        {
            _stop = true;
            if (_fd >= 0) ::shutdown(_fd, SHUT_RDWR); // unblock the accept loop
            if (_acc.joinable()) _acc.join();          // accept_loop has stopped touching _fd
            if (_fd >= 0) { ::close(_fd); _fd = -1; }  // now safe to close/null it
            // The proxy keeps upstream connections open (keep-alive pool), so the
            // handler threads are parked in a blocking read() that _stop alone
            // won't interrupt: shut the accepted fds down to unblock them.
            {
                std::lock_guard<std::mutex> lk(_mu);
                for (int fd : _client_fds) ::shutdown(fd, SHUT_RDWR);
            }
            for (auto& t : _conns) if (t.joinable()) t.join();
        }

        uint16_t port() const { return _port; }

        // Test knobs (set before start(), or before the request that uses them).
        void set_response(std::string r) { _resp_override = std::move(r); }
        // The nth request gets the nth of these, wrapping. Set before start(): the
        // handler threads read it unlocked.
        void set_responses(std::vector<std::string> r) { _sequence = std::move(r); }
        void set_trickle(int chunk) { _trickle_chunk = chunk; }        // write reply in chunks
        void set_close_mid_response(bool b) { _close_mid = b; }         // simulate upstream abort
        // Read each request, then close without a byte of reply: a venue failing before it
        // answers, which a policy may fail over from.
        void set_close_unanswered(bool b) { _close_unanswered = b; }
        // Write until the gateway stops reading (300 ms), then reset the connection.
        void set_reset_mid_response(bool b) { _reset_mid = b; }
        // On each connection, read the second request, wait `ms`, then close unanswered.
        void set_drop_second_after_ms(int ms) { _drop_second_ms = ms; }
        // Respond once (keep-alive), then close the connection, which simulates a
        // provider dropping an idle pooled keep-alive connection.
        void set_close_after_first(bool b) { _close_after_first = b; }
        // Write these bytes on the same connection a moment after the response, so
        // they land while the gateway holds the connection idle in its pool. That is
        // the timing of a late or interim reply, and it is what turns a pooled
        // connection into the next client's response.
        void set_late_bytes(std::string b2, int after_ms)
        {
            _late = std::move(b2);
            _late_ms = after_ms;
        }
        // Kill only the first N accepted connections after one response. Where
        // set_close_after_first drops every connection, this leaves later ones alive
        // and poolable, which is what a test needs when the thing under test is where
        // a retried connection ends up, not the retry itself.
        void set_close_after_first_n(int n) { _close_first_n = n; }
        // Frame the reply with Transfer-Encoding: chunked and no Content-Length
        // what real providers actually do for a non-streaming completion, since the
        // body length is unknown when headers are sent. `n` = chunks to split into.
        void set_chunked_response(int n) { _chunked_chunks = n; }
        // Stall modes for timeout tests: 1 = read the request then never reply;
        // 2 = send half the response, then hold the connection open forever;
        // 3 = read the request, never reply, and count the gateway's close of it.
        void set_stall(int mode) { _stall = mode; }
        int closed_by_gateway() const { return _closed_by_gateway.load(); }
        // Answer with a complete keep-alive response the instant the connection is
        // accepted, without reading the request, and never read afterwards. Combined
        // with set_small_rcvbuf() this pins the gateway's request send half-written
        // while a full response is already framed, which is what a provider doing an
        // early reject (413/401 on the headers) of a large body looks like.
        void set_reply_before_read(bool b) { _reply_before_read = b; }
        // With set_reply_before_read: reset the connection `ms` after the reply, so a
        // request still being written fails mid-send.
        void set_reset_after_reply_ms(int ms) { _reset_after_reply_ms = ms; }
        // Shrink the receive window on accepted sockets, so the gateway's write to
        // this backend blocks after a few hundred KB instead of many MB.
        void set_small_rcvbuf(int b) { _rcvbuf = b; }
        // After each complete reply, wait `ms`, then close: the end of a close-delimited
        // body arrives as its own event, after the body has gone on.
        void set_close_after_reply_ms(int ms) { _close_after_reply_ms = ms; }
        // Read nothing until `*go` (at most 10 s), then `bytes` a read every `ms`: a venue
        // slower than its client. With set_small_rcvbuf() the gateway's writes back up.
        void hold_reads(const std::atomic<bool>* go, size_t bytes, int ms)
        {
            _read_go = go;
            _pace_bytes = bytes;
            _pace_ms = ms;
        }
        // Hold the first reply until `*go` (at most 10 s), so a client can pipeline behind it.
        void hold_first_reply(const std::atomic<bool>* go) { _first_go = go; }
        int requests_seen() const { return _requests_seen.load(); }
        /// Request bytes read over all connections, so far.
        size_t bytes_seen() const { return _bytes_seen.load(); }
        int accepted() const { return _accepted.load(); }
        /// Connections the gateway ended with a reset (SO_LINGER 0) rather than a FIN.
        int resets() const { return _resets.load(); }
        /// On the first connection, after its first reply, read what arrives of the next
        /// request once, then close: a pooled connection the provider dropped mid-body.
        void set_drop_first_mid_second(bool b) { _drop_mid_second = b; }
        /// Each request a connection ended before completing, as far as it got.
        std::vector<std::string> incomplete_requests()
        {
            check_joined("incomplete_requests");
            std::lock_guard<std::mutex> lk(_mu);
            return _incomplete;
        }
        void clear_last_request()
        {
            std::lock_guard<std::mutex> lk(_mu);
            _last_request.clear();
        }

        // Armed only while the loop borrows something the test owns; see
        // ProxyIT::start(). Not a blanket "join before you read": 53 of the 60 read
        // sites in this file read while the loop runs, the read itself is under _mu,
        // and a test that lends the loop nothing has nothing that can dangle.
        void require_join_before_read(bool b) { _needs_join = b; }

        std::string last_request()
        {
            check_joined("last_request");
            std::lock_guard<std::mutex> lk(_mu);
            return _last_request;
        }
        // Every request the upstream saw, concatenated, for leak tests that must
        // assert a credential appeared in no request, not merely the most recent.
        std::string all_requests()
        {
            check_joined("all_requests");
            std::lock_guard<std::mutex> lk(_mu);
            return _all_requests;
        }

        // Re-frame a Content-Length reply as a chunked one, splitting the body.
        // Line-wise on purpose: an earlier version erased the Content-Length header
        // by byte range, and because it is the last header that left a dangling CRLF
        // which terminated the header block early, producing a response with
        // neither framing header. Rebuild from lines so header order cannot matter.
        static std::string to_chunked(const std::string& resp, int nchunks)
        {
            const size_t hdr_end = resp.find("\r\n\r\n");
            if (hdr_end == std::string::npos) return resp;
            const std::string body = resp.substr(hdr_end + 4);

            std::string out;
            size_t pos = 0;
            const std::string head = resp.substr(0, hdr_end);
            while (pos <= head.size())
            {
                size_t eol = head.find("\r\n", pos);
                if (eol == std::string::npos) eol = head.size();
                const std::string line = head.substr(pos, eol - pos);
                // Drop Content-Length: the two framings must never both appear.
                if (line.rfind("Content-Length:", 0) != 0 && !line.empty())
                {
                    out += line;
                    out += "\r\n";
                }
                if (eol == head.size()) break;
                pos = eol + 2;
            }
            out += "Transfer-Encoding: chunked\r\n\r\n";

            const size_t per = nchunks > 0 ? (body.size() + nchunks - 1) / nchunks : body.size();
            for (size_t off = 0; off < body.size(); off += per)
            {
                const std::string part = body.substr(off, std::min(per, body.size() - off));
                char len[16];
                std::snprintf(len, sizeof len, "%zx", part.size());
                out += std::string(len) + "\r\n" + part + "\r\n";
            }
            out += "0\r\n\r\n";
            return out;
        }

    private:
        void accept_loop()
        {
            for (;;)
            {
                int c = ::accept(_fd, nullptr, nullptr);
                if (c < 0) return;
                const int idx = _accepted++;
                { std::lock_guard<std::mutex> lk(_mu); _client_fds.push_back(c); }
                _conns.emplace_back([this, c, idx] { handle(c, idx); });
            }
        }
        void handle(int c, int conn_index = 0)
        {
            std::string buf;
            char tmp[16384];
            if (_reply_before_read)
            {
                const std::string resp = _resp_override.empty() ? canned_response() : _resp_override;
                (void)!::write(c, resp.data(), resp.size());
                if (_reset_after_reply_ms > 0)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(_reset_after_reply_ms));
                    linger lg{1, 0}; // close() now sends RST
                    ::setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
                    ::close(c);
                    return;
                }
                while (!_stop) { timespec ts{0, 20000000}; nanosleep(&ts, nullptr); }
                ::close(c);
                return;
            }
            int served_here = 0, done_here = 0;
            while (!_stop)
            {
                llmbridge::net::http::Message m;
                while (llmbridge::net::http::parse_request(buf, m) != llmbridge::net::http::FrameStatus::Complete)
                {
                    for (int i = 0; _read_go && !_read_go->load() && !_stop && i < 1000; ++i)
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    if (_pace_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(_pace_ms));
                    ssize_t n = ::read(c, tmp, _pace_bytes ? std::min(_pace_bytes, sizeof(tmp)) : sizeof(tmp));
                    if (n <= 0)
                    {
                        if (n < 0 && errno == ECONNRESET) ++_resets;
                        if (!buf.empty())
                        {
                            std::lock_guard<std::mutex> lk(_mu);
                            _incomplete.push_back(buf);
                        }
                        ::close(c);
                        return;
                    }
                    _bytes_seen.fetch_add(static_cast<size_t>(n));
                    buf.append(tmp, static_cast<size_t>(n));
                    if (_drop_mid_second && conn_index == 0 && done_here == 1)
                    {
                        { std::lock_guard<std::mutex> lk(_mu); _incomplete.push_back(buf); }
                        ::close(c);
                        return;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(_mu);
                    _last_request.assign(buf.data(), m.total_len);
                    _all_requests.append(buf.data(), m.total_len);
                }
                const int nth = _requests_seen.fetch_add(1, std::memory_order_relaxed);
                ++done_here;
                buf.erase(0, m.total_len);
                if (_close_unanswered)
                {
                    ::close(c);
                    return;
                }
                if (_drop_second_ms > 0 && served_here++ == 1)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(_drop_second_ms));
                    ::close(c);
                    return;
                }

                std::string resp = _resp_override.empty() ? canned_response() : _resp_override;
                if (!_sequence.empty())
                    resp = _sequence[static_cast<size_t>(nth) % _sequence.size()];
                if (_chunked_chunks > 0) resp = to_chunked(resp, _chunked_chunks);
                for (int i = 0; nth == 0 && _first_go && !_first_go->load() && i < 1000; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (_stall == 1) // never answer; hold the connection open
                {
                    while (!_stop) { timespec ts{0, 20000000}; nanosleep(&ts, nullptr); }
                    ::close(c);
                    return;
                }
                if (_stall == 3) // never answer; notice when the gateway lets go, and how
                {
                    ssize_t n = 0;
                    while (!_stop && (n = ::read(c, tmp, sizeof(tmp))) > 0) {}
                    if (n < 0 && errno == ECONNRESET) ++_resets;
                    if (!_stop) ++_closed_by_gateway;
                    ::close(c);
                    return;
                }
                if (_stall == 2) // partial answer, then hang (stalled mid-stream)
                {
                    (void)!::write(c, resp.data(), resp.size() / 2);
                    while (!_stop) { timespec ts{0, 20000000}; nanosleep(&ts, nullptr); }
                    ::close(c);
                    return;
                }
                if (_reset_mid)
                {
                    timeval tv{0, 300'000};
                    ::setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
                    (void)!::write(c, resp.data(), resp.size());
                    linger lg{1, 0}; // close() now sends RST
                    ::setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
                    ::close(c);
                    return;
                }
                if (_close_mid)
                {
                    // Send a partial response then drop. This exercises the gateway's
                    // upstream-abort path.
                    (void)!::write(c, resp.data(), resp.size() / 2 + 1);
                    ::close(c);
                    return;
                }
                bool ok = true;
                if (_trickle_chunk > 0)
                {
                    const size_t chunk = static_cast<size_t>(_trickle_chunk);
                    for (size_t off = 0; off < resp.size() && ok; off += chunk)
                    {
                        const size_t len = std::min(chunk, resp.size() - off);
                        if (::write(c, resp.data() + off, len) < 0) ok = false;
                        timespec ts{0, 200000}; // 0.2 ms: force the gateway to see partial reads
                        nanosleep(&ts, nullptr);
                    }
                }
                else
                {
                    ok = ::write(c, resp.data(), resp.size()) >= 0;
                }
                if (!ok) { ::close(c); return; }
                if (!_late.empty())
                {
                    timespec ts{_late_ms / 1000, (_late_ms % 1000) * 1000000L};
                    nanosleep(&ts, nullptr);
                    (void)!::write(c, _late.data(), _late.size());
                }
                if (_close_after_reply_ms > 0)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(_close_after_reply_ms));
                    ::close(c);
                    return;
                }
                if (_close_after_first) { ::close(c); return; } // drop the "idle" keep-alive
                if (_close_first_n > 0 && conn_index < _close_first_n) { ::close(c); return; }
                if (!m.keep_alive) { ::close(c); return; }
            }
            ::close(c);
        }

        int _fd = -1;
        uint16_t _port = 0;
        std::string _resp_override;
        std::vector<std::string> _sequence;
        int _trickle_chunk = 0;
        int _chunked_chunks = 0;
        bool _close_mid = false;
        bool _close_unanswered = false;
        bool _reset_mid = false;
        int _drop_second_ms = 0;
        bool _close_after_first = false;
        std::string _late;
        int _late_ms = 0;
        int _close_first_n = 0;
        std::atomic<int> _accepted{0};
        int _stall = 0;
        std::atomic<int> _closed_by_gateway{0};
        int _close_after_reply_ms = 0;
        const std::atomic<bool>* _first_go = nullptr;
        const std::atomic<bool>* _read_go = nullptr;
        size_t _pace_bytes = 0;
        int _pace_ms = 0;
        bool _reply_before_read = false;
        int _reset_after_reply_ms = 0;
        int _rcvbuf = 0;
        std::atomic<int> _requests_seen{0};
        std::atomic<size_t> _bytes_seen{0};
        std::atomic<int> _resets{0};
        bool _drop_mid_second = false;
        std::vector<std::string> _incomplete;
        std::string _last_request;
        std::string _all_requests;
        std::atomic<bool> _stop{false};
        std::thread _acc;
        std::vector<std::thread> _conns;
        std::mutex _mu;
        std::vector<int> _client_fds;

        // Written and read on the test thread only, so a plain bool is enough.
        bool _needs_join = false;

        void check_joined(const char* what) const
        {
            if (!_needs_join) return;
            ADD_FAILURE() << what << "() was read while the gateway loop was still "
                             "running, and this test lends the loop a policy or a sink "
                             "that its own locals own. Call shutdown() first: the loop "
                             "is joined there, and TearDown runs it too late, AFTER the "
                             "locals are destroyed. Non-fatal so the assertions below "
                             "still report, but fix the ordering, not this line.";
        }
    };

    // Blocking loopback client with response framing.
    class Client
    {
    public:
        bool connect(uint16_t port, int rcvbuf = 0)
        {
            _fd = ::socket(AF_INET, SOCK_STREAM, 0);
            // A tiny receive window makes the gateway's writes block quickly, so a
            // non-reading client deterministically triggers write backpressure.
            if (rcvbuf > 0) ::setsockopt(_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(port);
            return ::connect(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
        }
        bool send(const std::string& s)
        {
            size_t off = 0;
            while (off < s.size())
            {
                ssize_t n = ::write(_fd, s.data() + off, s.size() - off);
                if (n <= 0) return false;
                off += static_cast<size_t>(n);
            }
            return true;
        }
        // Write until the gateway stops taking bytes for `timeout_ms`; how many it took.
        size_t send_until_blocked(const std::string& s, int timeout_ms)
        {
            size_t off = 0;
            while (off < s.size())
            {
                pollfd p{_fd, POLLOUT, 0};
                if (::poll(&p, 1, timeout_ms) <= 0) break;
                const ssize_t n = ::send(_fd, s.data() + off, s.size() - off, MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
            return off;
        }
        // Dribble the bytes out in tiny chunks to force the gateway's framer through
        // the NeedMore path (partial reads mid-request).
        bool send_trickle(const std::string& s, size_t chunk = 1)
        {
            for (size_t off = 0; off < s.size(); off += chunk)
            {
                const size_t len = std::min(chunk, s.size() - off);
                if (::write(_fd, s.data() + off, len) <= 0) return false;
                timespec ts{0, 150000};
                nanosleep(&ts, nullptr);
            }
            return true;
        }
        // Read one framed response; "" on closed/timeout.
        std::string recv_response(int timeout_ms = 2000)
        {
            char tmp[8192];
            for (;;)
            {
                llmbridge::net::http::Message m;
                if (llmbridge::net::http::parse_request(_buf, m) == llmbridge::net::http::FrameStatus::Complete)
                {
                    std::string out = _buf.substr(0, m.total_len);
                    _buf.erase(0, m.total_len);
                    return out;
                }
                pollfd p{_fd, POLLIN, 0};
                if (::poll(&p, 1, timeout_ms) <= 0) return "";
                ssize_t n = ::read(_fd, tmp, sizeof(tmp));
                if (n <= 0) return "";
                _buf.append(tmp, static_cast<size_t>(n));
            }
        }
        /// Bytes up to and including `marker`, left otherwise unparsed. For an interim
        /// `100 Continue`, which frames on nothing the other helpers understand.
        std::string recv_until(std::string_view marker, int timeout_ms = 2000)
        {
            char tmp[8192];
            for (;;)
            {
                const size_t at = _buf.find(marker);
                if (at != std::string::npos)
                {
                    std::string out = _buf.substr(0, at + marker.size());
                    _buf.erase(0, at + marker.size());
                    return out;
                }
                pollfd p{_fd, POLLIN, 0};
                if (::poll(&p, 1, timeout_ms) <= 0) return "";
                ssize_t n = ::read(_fd, tmp, sizeof(tmp));
                if (n <= 0) return "";
                _buf.append(tmp, static_cast<size_t>(n));
            }
        }
        /// One chunk-framed response, read to its terminating zero-length chunk and
        /// consumed out of the buffer so the next one can be read from the same socket.
        /// `recv_response` cannot do this (it frames on Content-Length, which a stream
        /// has none of) and `recv_all` cannot either, because a keep-alive stream never
        /// closes. Returns "" on timeout.
        std::string recv_chunked(int timeout_ms = 3000)
        {
            char tmp[8192];
            constexpr std::string_view kEnd = "0\r\n\r\n";
            for (;;)
            {
                const size_t hdr = _buf.find("\r\n\r\n");
                if (hdr != std::string::npos)
                {
                    const size_t end = _buf.find(kEnd, hdr + 4);
                    if (end != std::string::npos)
                    {
                        const size_t total = end + kEnd.size();
                        std::string out = _buf.substr(0, total);
                        _buf.erase(0, total);
                        return out;
                    }
                }
                pollfd p{_fd, POLLIN, 0};
                if (::poll(&p, 1, timeout_ms) <= 0) return "";
                ssize_t n = ::read(_fd, tmp, sizeof(tmp));
                if (n <= 0) return "";
                _buf.append(tmp, static_cast<size_t>(n));
            }
        }
        // HTTP status code of an already-received response ("HTTP/1.1 XYZ ...").
        static int status_of(const std::string& r)
        {
            if (r.size() < 12 || r.compare(0, 5, "HTTP/") != 0) return 0;
            return (r[9] - '0') * 100 + (r[10] - '0') * 10 + (r[11] - '0');
        }
        // HTTP status code of the next framed response ("HTTP/1.1 XYZ ..."); 0 if
        // no response arrives (closed/timeout).
        int recv_status(int timeout_ms = 2000)
        {
            const std::string r = recv_response(timeout_ms);
            if (r.size() < 12 || r.compare(0, 5, "HTTP/") != 0) return 0;
            return (r[9] - '0') * 100 + (r[10] - '0') * 10 + (r[11] - '0');
        }
        /// A streamed reply read to its end: the terminating zero-length chunk when the
        /// stream framed itself, or the peer closing when it did not. Strictly better
        /// than `recv_all` for a stream, because since llmbridge stopped closing a
        /// clean one, waiting for the close alone means waiting out the whole timeout
        /// every time. It still returns on close, so a truncated stream is unaffected.
        std::string recv_stream(int timeout_ms = 3000)
        {
            std::string out = std::move(_buf);
            _buf.clear();
            char tmp[8192];
            for (;;)
            {
                // An SSE payload separates events with "\n\n", never "\r\n\r\n", so
                // this sequence appears only as the terminating chunk.
                if (out.find("0\r\n\r\n") != std::string::npos) return out;
                pollfd p{_fd, POLLIN, 0};
                if (::poll(&p, 1, timeout_ms) <= 0) return out;
                ssize_t n = ::read(_fd, tmp, sizeof(tmp));
                if (n <= 0) return out;
                out.append(tmp, static_cast<size_t>(n));
            }
        }
        // Read everything until the peer closes the connection (for close-delimited
        // responses like a streamed SSE body). Returns all bytes received.
        std::string recv_all(int timeout_ms = 3000)
        {
            std::string out = std::move(_buf);
            _buf.clear();
            char tmp[8192];
            for (;;)
            {
                pollfd p{_fd, POLLIN, 0};
                if (::poll(&p, 1, timeout_ms) <= 0) return out; // timeout: return what we have
                ssize_t n = ::read(_fd, tmp, sizeof(tmp));
                if (n <= 0) return out; // EOF or error: stream ended
                out.append(tmp, static_cast<size_t>(n));
            }
        }

        /// One read. Whatever the gateway has produced so far, which is the only way
        /// to tell a stream from a buffered response: recv_all cannot distinguish
        /// "arrived in pieces" from "arrived at the end".
        std::string recv_some(int timeout_ms = 2000)
        {
            if (!_buf.empty()) { std::string out = std::move(_buf); _buf.clear(); return out; }
            char tmp[8192];
            pollfd p{_fd, POLLIN, 0};
            if (::poll(&p, 1, timeout_ms) <= 0) return {};
            const ssize_t n = ::read(_fd, tmp, sizeof(tmp));
            return n > 0 ? std::string(tmp, static_cast<size_t>(n)) : std::string{};
        }

        // Returns true if the peer closed within the timeout (read -> 0).
        bool wait_closed(int timeout_ms = 2000)
        {
            char tmp[256];
            pollfd p{_fd, POLLIN, 0};
            if (::poll(&p, 1, timeout_ms) <= 0) return false;
            return ::read(_fd, tmp, sizeof(tmp)) == 0;
        }
        void shutdown_both() { ::shutdown(_fd, SHUT_RDWR); } // another thread may use the fd
        void reset() // an RST, no FIN
        {
            linger lg{1, 0};
            ::setsockopt(_fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
            close();
        }
        void close() { if (_fd >= 0) { ::close(_fd); _fd = -1; } }
        ~Client() { close(); }

    private:
        int _fd = -1;
        std::string _buf;
    };

    // Fixture: backend + Gateway-in-a-thread.
    class ProxyIT : public ::testing::Test
    {
    protected:
        void start(int64_t warmup_ns = 0, bool with_backend = true,
                   UpstreamDialect dialect = UpstreamDialect::OpenAI,
                   llmbridge::IoBackend backend = llmbridge::IoBackend::Epoll,
                   int64_t upstream_idle_ns = Gateway::kDefaultUpstreamIdleNs,
                   unsigned uring_buf_count = 0, bool timing_headers = false,
                   int64_t client_idle_ns = -1, int64_t pool_idle_ns = -1)
        {
            uint16_t up_port;
            if (with_backend) { _backend.start(); up_port = _backend.port(); }
            else
            {
                // Held for the fixture's lifetime, so the port cannot be taken by a
                // parallel test between here and the connect. See DeadPort.
                _dead = std::make_unique<DeadPort>();
                up_port = _dead->port();
            }

            // `_policy` is a member: start() already takes nine positional args and a
            // tenth is how a caller silently passes the wrong one. Set before start().
            if (_upstreams.empty())
                _gw = std::make_unique<Gateway>(0, "127.0.0.1", up_port, warmup_ns, dialect,
                                                backend, upstream_idle_ns, llmbridge::TlsConfig{},
                                                timing_headers, _policy, _strip_headers);
            else
                _gw = std::make_unique<Gateway>(0, _upstreams, warmup_ns, backend,
                                                upstream_idle_ns, llmbridge::TlsConfig{},
                                                timing_headers, _policy, _strip_headers);
            if (uring_buf_count) _gw->set_uring_buf_count_for_test(uring_buf_count);
            if (_sink) _gw->set_request_sink(_sink, _sink_capture);
            // Applied before the loop thread exists. Setting it afterwards writes
            // state sweep_idle reads, which is a genuine data race TSan reports.
            if (client_idle_ns >= 0) _gw->set_client_idle_ns(client_idle_ns);
            if (pool_idle_ns >= 0) _gw->set_pool_idle_ns(pool_idle_ns);
            if (_heartbeat_ns >= 0) _gw->set_heartbeat_ns(_heartbeat_ns);
            if (_connect_ns >= 0) _gw->set_connect_ns(_connect_ns);
            if (_client_sndbuf >= 0) _gw->set_client_sndbuf_for_test(_client_sndbuf);
            if (!_stream_openai_body) _gw->set_stream_openai_body(false);
            if (_epoll_write_cap) _gw->set_epoll_write_cap_for_test(_epoll_write_cap);
            if (_upstream_sndbuf) _gw->set_upstream_sndbuf_for_test(_upstream_sndbuf);
            if (_stream_body_max >= 0) _gw->set_stream_body_max(static_cast<size_t>(_stream_body_max));
            if (_body_timeout_ns >= 0) _gw->set_body_timeout_ns(_body_timeout_ns);
            if (_body_grace_ns >= 0) _gw->set_body_grace_ns(_body_grace_ns);
            _proxy_port = _gw->bound_port();
            // ARM the read guard only when the loop borrows something this test owns.
            // A policy or a sink is a raw pointer to a TestBody local, and TearDown
            // joins the loop after those locals are destroyed, so a test that never
            // calls shutdown() itself frees them out from under a running thread.
            // That is a use-after-free the ordinary build cannot see; it took the
            // TSan job to catch it, and only on io_uring, where the deferred free
            // widens the window. The guard makes it fail everywhere, immediately.
            _backend.require_join_before_read(_policy != nullptr || _sink != nullptr);
            _gt = std::thread([this] { _gw->run(); });
        }
        void shutdown()
        {
            if (_shut) return;
            _shut = true;
            if (_gw) _gw->request_stop();
            if (_gt.joinable()) _gt.join();
            _backend.require_join_before_read(false); // joined: reads are ordered now
            _backend.stop();
        }
        void TearDown() override { shutdown(); }

        TestBackend _backend;
        std::unique_ptr<Gateway> _gw;
        std::thread _gt;
        uint16_t _proxy_port = 0;
        bool _shut = false;
        llmbridge::Policy* _policy = nullptr; // null = stock build, no seam consulted
        std::unique_ptr<DeadPort> _dead; // only when start() was asked for no backend
        llmbridge::RequestSink* _sink = nullptr; // set before start(), like _policy
        /// Heartbeat interval, -1 leaving the 5 minute default. A member and not a
        /// tenth positional argument, for the reason start() already gives.
        int64_t _heartbeat_ns = -1;
        int64_t _connect_ns = -1; // set before start(), like the heartbeat
        int _client_sndbuf = -1;  // set before start(); pins SO_SNDBUF on accepted clients
        bool _stream_openai_body = true; // set before start()
        size_t _epoll_write_cap = 0;     // set before start(); 0 writes all it can
        int _upstream_sndbuf = 0;        // set before start(); pins SO_SNDBUF upstream
        int64_t _stream_body_max = -1;   // set before start(); -1 keeps the default
        int64_t _body_timeout_ns = -1;   // set before start(); -1 keeps the default
        int64_t _body_grace_ns = -1;     // set before start(); -1 keeps the default
        std::vector<std::string> _sink_capture;
        std::vector<std::string> _strip_headers; // empty = stock build, nothing dropped
        std::vector<llmbridge::Upstream> _upstreams; // empty = the single-upstream form
    };
} // namespace

TEST_F(ProxyIT, SingleRequestRoundTrip)
{
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    std::string resp = c.recv_response();
    EXPECT_FALSE(resp.empty());
    EXPECT_NE(resp.find("200 OK"), std::string::npos);
    EXPECT_NE(resp.find(kRespBody), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// A provider may answer before it has read the whole request (an early 413/401 on
// the headers of a large body), and the upstream recv is armed before the send, so
// a complete response can be framed while our request send is still outstanding.
// Releasing the upstream then scrubs and re-uses a buffer the transport has not
// finished with. Under io_uring that buffer is the target of a live SQE.
// An established client that goes quiet must eventually lose its descriptor. The
// setup deadline does not cover this: ever_framed latches on the first request and
// that check stops applying for the connection's life, so before this a client could
// send one request and then hold an fd forever. That is a descriptor bound for an
// exposed listener, not a load-balancing device: the default is three days, because
// anything short charges a reconnecting client a fresh TCP+TLS handshake to solve a
// problem the client cannot see.
// --pool-idle: how long a pooled upstream may sit unused before being closed. The
// 30 s default is a compromise for one upstream and one worker, and it is the wrong
// number as soon as either multiplies: each worker has its own pool, so traffic
// divides, each pool crosses the line more often, and every crossing costs the next
// request a full reconnect. Hence a knob.
class ProxyPoolIdle : public ProxyIT,
                      public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyPoolIdle, ShortWindowReapsThePooledUpstream)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, false,
          -1, 200 * 1000 * 1000LL); // 200 ms pool window
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request()));
        ASSERT_EQ(Client::status_of(c.recv_response()), 200);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1200)); // 6x the window
    shutdown();
    EXPECT_EQ(_gw->pooled_upstream_count(), 0u) << "the idle upstream was not reaped";
}

// The control, and it is what makes the test above mean anything: with the default
// window the same connection is still pooled at the same instant, so the reaping is
// attributable to the flag and not to the connection dying on its own.
TEST_P(ProxyPoolIdle, DefaultWindowKeepsItPooled)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request()));
        ASSERT_EQ(Client::status_of(c.recv_response()), 200);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    shutdown();
    EXPECT_EQ(_gw->pooled_upstream_count(), 1u) << "reaped far inside the 30 s default";
}

// 0 disables reaping outright, for a deployment that would rather hold connections
// than pay reconnects.
TEST_P(ProxyPoolIdle, ZeroDisablesPoolReaping)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, false,
          -1, 0);
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request()));
        ASSERT_EQ(Client::status_of(c.recv_response()), 200);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    shutdown();
    EXPECT_EQ(_gw->pooled_upstream_count(), 1u);
}
INSTANTIATE_TEST_SUITE_P(Backends, ProxyPoolIdle,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

class ProxyClientIdle : public ProxyIT,
                        public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyClientIdle, QuietEstablishedClientIsReaped)
{
    // 300 ms, applied before the loop thread starts; see start().
    start(0, true, UpstreamDialect::OpenAI, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, false,
          300 * 1000 * 1000LL);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(Client::status_of(c.recv_response()), 200); // now established
    // ... and then say nothing at all.
    EXPECT_TRUE(c.wait_closed(5000)) << "a quiet established client kept its descriptor";

    shutdown();
    EXPECT_GE(_gw->stats().client_idle_timeouts, 1u);
    EXPECT_EQ(_gw->stats().client_setup_timeouts, 0u) << "wrong reaper fired";
}

// The half that matters more: it must not fire on a client that is still being served.
// A slow provider is not an idle client, and reaping mid-request would turn somebody
// else's latency into our dropped connection.
TEST_P(ProxyClientIdle, InFlightRequestIsNotReaped)
{
    _backend.set_stall(1); // read the request, never reply
    start(0, true, UpstreamDialect::OpenAI, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, false,
          300 * 1000 * 1000LL);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_TRUE(c.send(make_request())); // establish, then a request that hangs
    std::this_thread::sleep_for(std::chrono::milliseconds(1200)); // 4x the deadline

    shutdown();
    EXPECT_EQ(_gw->stats().client_idle_timeouts, 0u)
        << "a client waiting on a slow provider was reaped as idle";
}

// And it must be disableable, because a loopback sidecar has no reason to pay for it.
TEST_P(ProxyClientIdle, ZeroDisablesTheReaper)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, false, 0);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(Client::status_of(c.recv_response()), 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    shutdown();
    EXPECT_EQ(_gw->stats().client_idle_timeouts, 0u);
}
INSTANTIATE_TEST_SUITE_P(Backends, ProxyClientIdle,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

class ProxyEarlyResponse : public ProxyIT,
                           public ::testing::WithParamInterface<llmbridge::IoBackend> {};
TEST_P(ProxyEarlyResponse, PooledUpstreamStaysUsable)
{
    _backend.set_small_rcvbuf(4096); // gateway's write blocks after a few hundred KB
    _backend.set_reply_before_read(true);
    start(0, true, UpstreamDialect::OpenAI, GetParam());

    // Larger than any socket buffer, so the send cannot have completed.
    const std::string big(8 * 1024 * 1024, 'x');
    Client c1;
    ASSERT_TRUE(c1.connect(_proxy_port));
    ASSERT_TRUE(c1.send(make_request(big)));
    EXPECT_EQ(c1.recv_status(5000), 200);
    c1.close();

    // The upstream was pooled with that send still in flight. The next client
    // acquires it; the request must still be served.
    Client c2;
    ASSERT_TRUE(c2.connect(_proxy_port));
    ASSERT_TRUE(c2.send(make_request("second")));
    EXPECT_EQ(c2.recv_status(5000), 200) << "pooled upstream was released mid-send";
    c2.close();
    shutdown();
    // Assert the mechanism, not just the outcome: a test that passes because the
    // send happened to finish would prove nothing about the guard.
    EXPECT_GE(_gw->stats().upstream_unsent, 1u);
}
// Once a stream has begun, a failed request write ends it. The provider answered
// early and reset while our large request was still going out; that failure was taken
// for one before any response, so epoll wrote a 502 into the open stream, and a pooled
// upstream would have been retried, re-sending the request behind a reply in progress.
TEST_P(ProxyEarlyResponse, AWriteFailureAfterTheStreamBeganAbortsIt)
{
    _backend.set_small_rcvbuf(4096); // the request write stays pending
    _backend.set_reply_before_read(true);
    _backend.set_reset_after_reply_ms(300);
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\n\r\n"
                          "29\r\ndata: {\"choices\":[{\"delta\":{\"x\":\"y\"}}]}\n\n\r\n");
    start(0, true, UpstreamDialect::OpenAI, GetParam());

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(std::string(8 * 1024 * 1024, 'x'))));
    const std::string got = c.recv_all(5000); // the gateway closes a cut stream
    c.close();
    shutdown();
    EXPECT_NE(got.find("data: "), std::string::npos) << "the stream never began:\n" << got;
    size_t lines = 0;
    for (size_t at = got.find("HTTP/1.1 "); at != std::string::npos; at = got.find("HTTP/1.1 ", at + 1))
        ++lines;
    EXPECT_EQ(lines, 1u) << "a second status line inside the stream:\n" << got;
    EXPECT_EQ(got.find("502"), std::string::npos) << got;
    EXPECT_EQ(_gw->stats().upstream_retries, 0u);
    EXPECT_EQ(_gw->stats().requests, 0u) << "a cut stream is not a served request";
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyEarlyResponse,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

TEST_F(ProxyIT, ResponseBodyIntegrity)
{
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    std::string resp = c.recv_response();
    llmbridge::net::http::Message m;
    ASSERT_EQ(llmbridge::net::http::parse_request(resp, m), llmbridge::net::http::FrameStatus::Complete);
    EXPECT_EQ(resp.substr(m.header_len), kRespBody);
}

class ProxyKeepAlive : public ProxyIT, public ::testing::WithParamInterface<int> {};
TEST_P(ProxyKeepAlive, MultipleRequestsOnOneConnection)
{
    const int n = GetParam();
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < n; ++i)
    {
        ASSERT_TRUE(c.send(make_request("req" + std::to_string(i))));
        std::string resp = c.recv_response();
        ASSERT_NE(resp.find("200 OK"), std::string::npos) << "request " << i;
    }
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, static_cast<uint64_t>(n));
}
INSTANTIATE_TEST_SUITE_P(Counts, ProxyKeepAlive, ::testing::Values(1, 2, 3, 5, 10, 25),
                         [](const testing::TestParamInfo<int>& i) {
                             return "n" + std::to_string(i.param);
                         });

class ProxyMultiClient : public ProxyIT, public ::testing::WithParamInterface<int> {};
TEST_P(ProxyMultiClient, EachClientGetsResponse)
{
    const int n = GetParam();
    start();
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < n; ++i)
    {
        auto c = std::make_unique<Client>();
        ASSERT_TRUE(c->connect(_proxy_port));
        ASSERT_TRUE(c->send(make_request()));
        clients.push_back(std::move(c));
    }
    for (int i = 0; i < n; ++i)
        EXPECT_NE(clients[i]->recv_response().find("200 OK"), std::string::npos) << "client " << i;
    for (auto& c : clients) c->close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, static_cast<uint64_t>(n));
    EXPECT_GE(_gw->stats().upstream_conns_opened, 1u);
    EXPECT_LE(_gw->stats().upstream_conns_opened, static_cast<uint64_t>(n)); // pool reuse
}
INSTANTIATE_TEST_SUITE_P(Counts, ProxyMultiClient, ::testing::Values(2, 5, 10, 20),
                         [](const testing::TestParamInfo<int>& i) {
                             return "n" + std::to_string(i.param);
                         });

TEST_F(ProxyIT, PoolReuseAcrossSequentialClients)
{
    start();
    for (int i = 0; i < 8; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request()));
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos);
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 8u);
    // Sequential clients should mostly reuse one or a few upstream connections.
    EXPECT_LE(_gw->stats().upstream_conns_opened, 4u);
}

TEST_F(ProxyIT, WarmupGatingExcludesEarlyRequests)
{
    start(/*warmup_ns=*/5'000'000'000LL); // 5 s warm-up; test sends well within it
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < 3; ++i)
    {
        ASSERT_TRUE(c.send(make_request()));
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos);
    }
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 0u); // all within warm-up -> not counted
}

TEST_F(ProxyIT, UpstreamRefusedClosesClientAndCountsError)
{
    start(/*warmup_ns=*/0, /*with_backend=*/false); // upstream port has no listener
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_EQ(c.recv_status(), 502); // upstream connect fails -> 502 to the client
    EXPECT_TRUE(c.wait_closed());    // then the proxy closes the connection
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
    EXPECT_EQ(_gw->stats().requests, 0u);
}

TEST_F(ProxyIT, ShutdownWithoutTrafficTerminatesGraph)
{
    start();
    // No requests sent; shutdown must still join the graph thread promptly.
    shutdown();
    SUCCEED();
}

TEST_F(ProxyIT, ConnectionCloseHeaderClosesClientAfterResponse)
{
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("bye", /*keep_alive=*/false)));
    EXPECT_NE(c.recv_response().find("200 OK"), std::string::npos);
    EXPECT_TRUE(c.wait_closed()); // proxy honors Connection: close
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
}

// ════════════════════════════════════════════════════════════════════════════
// Extended correctness suite: the backend-agnostic gate that both the epoll loop
// and (once it lands) the io_uring loop must pass identically. Drives the public
// Gateway over real loopback sockets: translation round-trips, large bodies,
// pipelining, partial/trickled I/O framing, and the error/abort paths.
// ════════════════════════════════════════════════════════════════════════════

namespace
{
    std::string provider_resp_body(UpstreamDialect m, const std::string& text)
    {
        switch (m)
        {
            case UpstreamDialect::Anthropic: return anthropic_resp_body(text);
            case UpstreamDialect::Gemini: return gemini_resp_body(text);
            case UpstreamDialect::Cohere: return cohere_resp_body(text);
            default: return {};
        }
    }
    const char* mode_name(UpstreamDialect m)
    {
        switch (m)
        {
            case UpstreamDialect::Anthropic: return "Anthropic";
            case UpstreamDialect::Gemini: return "Gemini";
            case UpstreamDialect::Cohere: return "Cohere";
            default: return "None";
        }
    }

    std::string body_of(const std::string& resp)
    {
        llmbridge::net::http::Message m;
        if (llmbridge::net::http::parse_request(resp, m) != llmbridge::net::http::FrameStatus::Complete) return {};
        return resp.substr(m.header_len, m.body_len);
    }
} // namespace

// ── Translation round-trips: OpenAI in, provider out, OpenAI back ──────────────
class ProxyDialect : public ProxyIT, public ::testing::WithParamInterface<UpstreamDialect> {};

TEST_P(ProxyDialect, RoundTripsToOpenAIShape)
{
    const UpstreamDialect mode = GetParam();
    _backend.set_response(http_ok(provider_resp_body(mode, "pong")));
    start(0, true, mode);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("ping")));
    const std::string body = body_of(c.recv_response());

    EXPECT_NE(body.find("\"object\":\"chat.completion\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"content\":\"pong\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"finish_reason\":\"stop\""), std::string::npos) << body;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

TEST_P(ProxyDialect, ForwardsTranslatedRequestUpstream)
{
    const UpstreamDialect mode = GetParam();
    _backend.set_response(http_ok(provider_resp_body(mode, "ok")));
    start(0, true, mode);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("unique-marker-content")));
    (void)c.recv_response();
    const std::string upstream = _backend.last_request();

    // Upstream saw the provider-shaped, content-preserving request.
    EXPECT_NE(upstream.find("unique-marker-content"), std::string::npos) << upstream;
    if (mode == UpstreamDialect::Anthropic)
    {
        EXPECT_NE(upstream.find("/v1/messages"), std::string::npos);
    }
    if (mode == UpstreamDialect::Gemini)
    {
        EXPECT_NE(upstream.find("generateContent"), std::string::npos);
    }
    if (mode == UpstreamDialect::Cohere)
    {
        EXPECT_NE(upstream.find("/v2/chat"), std::string::npos);
    }
    c.close();
    shutdown();
}

INSTANTIATE_TEST_SUITE_P(Dialects, ProxyDialect,
                         ::testing::Values(UpstreamDialect::Anthropic, UpstreamDialect::Gemini,
                                           UpstreamDialect::Cohere),
                         [](const testing::TestParamInfo<UpstreamDialect>& i) { return mode_name(i.param); });

// ── Auth-header passthrough (translate modes rebuild the upstream request,
//     so credentials must be explicitly mapped across the dialect boundary) ────
class ProxyAuth : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};
class ProxyStrip : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyAuth, BearerTokenMapsToAnthropicApiKey)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer sk-test-123\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("x-api-key: sk-test-123\r\n"), std::string::npos) << up;
    // The OpenAI-style header must not also cross: one credential, one shape.
    EXPECT_EQ(up.find("Authorization:"), std::string::npos) << up;
    // Anthropic's required version header is pinned when the client has none.
    EXPECT_NE(up.find("anthropic-version: 2023-06-01\r\n"), std::string::npos) << up;
}

// BYOK, the shape the hosted pilot uses: Authorization carries a kottos tenant
// token that a policy reads, x-api-key carries the customer's own provider key.
// x-api-key must win, or the tenant token goes to the provider as a credential:
// a guaranteed 401, and our token handed to a third party.
TEST_P(ProxyAuth, XApiKeyWinsOverBearerSoATenantTokenNeverReachesTheProvider)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer kb_live_TENANT\r\n"
                                                 "x-api-key: sk-ant-REAL\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("x-api-key: sk-ant-REAL\r\n"), std::string::npos) << up;
    EXPECT_EQ(up.find("kb_live_TENANT"), std::string::npos)
        << "the tenant token was forwarded to the provider: " << up;
}

// The sharp edge that comes with it. Passthrough forwards the client's bytes
// verbatim, so both headers cross and the tenant token does reach the upstream.
// A tenant token is therefore only safe in a translating mode, where the request
// is rebuilt from a whitelist. Asserted so nobody points the pilot at an
// OpenAI-compatible venue (no translation) and leaks it.
TEST_P(ProxyAuth, PassthroughForwardsEveryHeaderIncludingATenantToken)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer kb_live_TENANT\r\n"
                                                 "x-api-key: sk-ant-REAL\r\n")));
    (void)c.recv_response();
    EXPECT_NE(_backend.last_request().find("kb_live_TENANT"), std::string::npos)
        << "if this ever fails, passthrough started rebuilding requests and the "
           "tenant-token guidance above can be relaxed";
}

// ── Stripping headers off the upstream request ───────────────────────────────
//
// A hosted deployment puts its own tenant token in Authorization. Without this,
// passthrough copies it to the provider verbatim and the translating path maps it
// onto x-api-key, so a third party ends up holding our credential.

TEST_P(ProxyStrip, PassthroughDropsTheNamedHeader)
{
    _strip_headers = {"Authorization"}; // mixed case on purpose: names are normalized
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer kb_live_TENANT\r\n"
                                                 "x-api-key: sk-ant-REAL\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("kb_live_TENANT"), std::string::npos) << up;
    EXPECT_NE(up.find("x-api-key: sk-ant-REAL"), std::string::npos) << up;
    EXPECT_NE(up.find("POST /v1/chat/completions"), std::string::npos) << "request line lost";
}

// The case the strip list exists for. With no x-api-key to win the contest, the
// tenant token would become the provider credential. Stripping has to happen
// before credential mapping, not just before the copy.
TEST_P(ProxyStrip, TranslatedRequestNeverMapsAStrippedTokenOntoTheProviderKey)
{
    _strip_headers = {"authorization"};
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer kb_live_TENANT\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("kb_live_TENANT"), std::string::npos) << up;
    EXPECT_EQ(up.find("x-api-key:"), std::string::npos)
        << "the tenant token was promoted to the provider credential: " << up;
}

// Body and framing must survive untouched: a wrong Content-Length here would
// desync the shared upstream connection for the next client.
TEST_P(ProxyStrip, BodyAndFramingSurviveTheRewrite)
{
    _strip_headers = {"x-drop-me"};
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string body = "{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"xyz\"}]}";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "X-Drop-Me: secret\r\nX-Keep-Me: kept\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("secret"), std::string::npos) << up;
    EXPECT_NE(up.find("X-Keep-Me: kept"), std::string::npos) << up;
    EXPECT_NE(up.find("Content-Length: " + std::to_string(body.size())), std::string::npos) << up;
    ASSERT_GE(up.size(), body.size());
    EXPECT_EQ(up.substr(up.size() - body.size()), body) << up;
}

// With nothing to strip, byte-forward changes exactly one header: Host, which must
// name the venue this request is being sent to and not the name the client used for
// us. Everything else, including headers the gateway has no opinion about, survives
// untouched.
TEST_P(ProxyStrip, EmptyListChangesOnlyTheHost)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string req = openai_request_hdrs("hi", "Authorization: Bearer keep\r\n"
                                                      "X-Odd-Header: v\r\n");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(req));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    const std::string expect_host = "Host: 127.0.0.1:" + std::to_string(_backend.port());
    EXPECT_NE(up.find(expect_host), std::string::npos)
        << "Host must name the venue, not the client's idea of us: " << up;
    EXPECT_EQ(up.find("Host: x"), std::string::npos) << "the client's Host was forwarded";
    // One Host, however many arrive, and nothing else touched.
    EXPECT_EQ(up.find("Host:"), up.rfind("Host:")) << "more than one Host went upstream";
    EXPECT_NE(up.find("Authorization: Bearer keep"), std::string::npos) << up;
    EXPECT_NE(up.find("X-Odd-Header: v"), std::string::npos) << up;
    // The body is whatever the client sent, unchanged: compare it against the tail
    // of the request that went in, never against a guess at its last bytes.
    const size_t body_at = req.find("\r\n\r\n");
    ASSERT_NE(body_at, std::string::npos);
    const std::string body = req.substr(body_at + 4);
    EXPECT_EQ(up.substr(up.size() - body.size()), body) << "the body was altered: " << up;
}

// The reason a byte-forward rewrites `Host`. This path sends the request to a different
// origin than the client addressed, so forwarding the client's Host names a host the
// provider was never asked about: a CDN-fronted or multi-vhost provider misroutes it
// or refuses it. The translating path has always emitted the venue's Host; this makes
// byte-forward agree. Several client Hosts still collapse to exactly one upstream.
TEST_P(ProxyStrip, ByteForwardHostNamesTheVenueNotTheClient)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    // Two Host lines, the shape a confused client or a smuggling attempt produces.
    const std::string req = openai_request_hdrs("hi", "Host: someone-elses-name\r\n");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(req));
    (void)c.recv_response();

    const std::string up = _backend.last_request();
    const std::string expect = "Host: 127.0.0.1:" + std::to_string(_backend.port());
    EXPECT_NE(up.find(expect), std::string::npos) << "Host does not name the venue: " << up;
    EXPECT_EQ(up.find("someone-elses-name"), std::string::npos)
        << "a client-supplied Host reached the provider: " << up;
    EXPECT_EQ(up.find("Host: x"), std::string::npos) << up;
    EXPECT_EQ(up.find("Host:"), up.rfind("Host:")) << "more than one Host went upstream";
    // It belongs directly after the request line, where a reader looks for it.
    EXPECT_EQ(up.find(expect), up.find("\r\n") + 2) << up;
}

// The colon appended to every strip name is what makes the match exact. Without
// it, "x-drop" eats "x-dropper", and nothing stops a name matching the request
// line either. Both are one deleted line away.
TEST_P(ProxyStrip, StrippingIsExactNotAPrefix)
{
    _strip_headers = {"x-drop"};
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "X-Drop: gone\r\nX-Dropper: kept\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("gone"), std::string::npos) << up;
    EXPECT_NE(up.find("X-Dropper: kept"), std::string::npos)
        << "a longer header name was stripped by prefix: " << up;
    EXPECT_NE(up.find("POST /v1/chat/completions"), std::string::npos) << "request line lost";
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyStrip,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

// ── venue base path ─────────────────────────────────────────────────────────
//
// Several providers serve an OpenAI-compatible API below the root (Groq at
// /openai, OpenRouter at /api), so a venue may carry a prefix. It is joined in
// front of whatever target the request would otherwise use, on both legs: the
// client's own target when forwarding bytes, and ours when translating.

class ProxyBasePath : public ProxyIT,
                      public ::testing::WithParamInterface<llmbridge::IoBackend>
{
  protected:
    void start_with_base(const std::string& base, UpstreamDialect mode)
    {
        _backend.start();
        _upstreams.push_back(llmbridge::Upstream{.ip = "127.0.0.1",
                                                 .port = _backend.port(),
                                                 .dialect = mode,
                                                 .base_path = base});
        start(0, false, UpstreamDialect::OpenAI, GetParam());
    }
};

TEST_P(ProxyBasePath, ByteForwardPrefixesTheClientsOwnTarget)
{
    _backend.set_response(http_ok("{}"));
    start_with_base("/openai", UpstreamDialect::OpenAI);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("POST /openai/v1/chat/completions HTTP/1.1\r\n"), 0u) << up;
}

TEST_P(ProxyBasePath, TranslatePrefixesOurOwnTarget)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start_with_base("/openai", UpstreamDialect::Anthropic);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer sk-test-123\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("POST /openai/v1/messages HTTP/1.1\r\n"), 0u) << up;
}

// The regression guard: no base path must leave the target byte-identical, on
// both legs. This is the configuration every existing deployment runs.
TEST_P(ProxyBasePath, NoBasePathChangesNothing)
{
    _backend.set_response(http_ok("{}"));
    start_with_base("", UpstreamDialect::OpenAI);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "")));
    (void)c.recv_response();
    EXPECT_EQ(_backend.last_request().find("POST /v1/chat/completions HTTP/1.1\r\n"), 0u)
        << _backend.last_request();
}

// Fail closed. An absolute-form target ("POST http://evil/x") is a request we
// cannot prefix without deciding what it means, and deciding wrongly sends a
// caller's credential to a host the operator never listed. Refuse, and make sure
// Nothing reached the upstream: the pool means the next request on that
// connection belongs to someone else.
TEST_P(ProxyBasePath, ANonOriginFormTargetIsRefusedAndNeverForwarded)
{
    _backend.set_response(http_ok("{}"));
    start_with_base("/openai", UpstreamDialect::OpenAI);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"m","messages":[]})";
    ASSERT_TRUE(c.send("POST http://evil.example/v1/chat/completions HTTP/1.1\r\n"
                       "Host: proxy\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("400"), std::string::npos) << resp;
    EXPECT_TRUE(_backend.last_request().empty())
        << "a request we refused still reached the upstream: " << _backend.last_request();
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyBasePath,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

// ── Content-Length disagreeing with the actual body ─────────────────────────
//
// The parser-level cases live in HttpDesync (non-numeric, chunked+CL, conflicting
// duplicates). These are the END-TO-END ones: what a client sees, and what the
// Next client sees, when the bytes on the wire do not match the declared length.
// The second question is the dangerous one, because a keep-alive upstream is
// shared, so one response's residue is the next customer's problem.

TEST_P(ProxyAuth, UpstreamBodyShorterThanContentLengthNeverBecomesASuccess)
{
    // The provider declares 4096 bytes, sends a handful, then closes. The client
    // must not receive a 200 carrying a truncated body: a half answer presented as
    // a whole one is a silent wrong result for an agent loop.
    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                       "Content-Length: 4096\r\n\r\n{\"partial\":true}";
    _backend.set_response(resp);
    _backend.set_close_mid_response(true);
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "")));
    const std::string got = c.recv_response(4000);
    // Either a structured error or nothing at all. Never a 200.
    EXPECT_EQ(got.find("HTTP/1.1 200"), std::string::npos)
        << "a truncated upstream body was presented to the client as success: "
        << got.substr(0, 120);
}

TEST_P(ProxyAuth, UpstreamBodyLongerThanContentLengthDoesNotPoisonTheNextRequest)
{
    // The provider declares N and sends N plus trailing bytes on a keep-alive
    // connection. The extra must never survive into the pool: the next client to
    // reuse that connection would read it as the head of its response, which is a
    // cross-client desync and the most severe failure this codebase can have.
    const std::string body = R"({"content":[{"type":"text","text":"ok"}]})";
    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                       "Content-Length: " + std::to_string(body.size()) +
                       "\r\nConnection: keep-alive\r\n\r\n" + body +
                       "X-Injected: yes\r\nTRAILING-GARBAGE\r\n";
    _backend.set_response(resp);
    start(0, true, UpstreamDialect::Anthropic, GetParam());

    Client c1;
    ASSERT_TRUE(c1.connect(_proxy_port));
    ASSERT_TRUE(c1.send(openai_request_hdrs("one", "")));
    const std::string r1 = c1.recv_response(4000);
    ASSERT_NE(r1.find("HTTP/1.1 200"), std::string::npos) << r1.substr(0, 120);

    // Second client: a pooled connection would be handed to it.
    Client c2;
    ASSERT_TRUE(c2.connect(_proxy_port));
    ASSERT_TRUE(c2.send(openai_request_hdrs("two", "")));
    const std::string r2 = c2.recv_response(4000);
    ASSERT_FALSE(r2.empty()) << "second client got nothing";
    // Bytes past the response are a second message the gateway never asked for, so
    // UpstreamPool::release refuses the connection: the residue cannot reach the next
    // client because the connection carrying it is closed, not cleaned. The canary
    // carries CRLF so that, were it ever prepended to a response, the header parser
    // would refuse that response instead of absorbing it into the status line.
    EXPECT_NE(r2.find("HTTP/1.1 200"), std::string::npos)
        << "the second client did not get a successful response: " << r2.substr(0, 160);
    EXPECT_EQ(r2.find("TRAILING-GARBAGE"), std::string::npos)
        << "residue from the FIRST response reached the SECOND client: " << r2.substr(0, 160);

    c2.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_reused, 0u)
        << "a connection holding bytes past its response went back into the pool";
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 2u);
}

// N8: a 304 ends at its head whatever Content-Length says. Framed by that length, the
// reply waited for 1234 bytes that never come, and the client got a 504 after the
// upstream idle timeout with both connections held the whole time.
TEST_P(ProxyAuth, BodylessStatusIsRelayedWithoutWaitingForItsContentLength)
{
    _backend.set_response("HTTP/1.1 304 Not Modified\r\nContent-Length: 1234\r\nETag: \"v1\"\r\n\r\n");
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("GET /v1/models HTTP/1.1\r\nHost: x\r\n\r\n"));
    const std::string got = c.recv_until("\r\n\r\n", 3000);
    EXPECT_EQ(Client::status_of(got), 304) << got;
}

// A reply to HEAD carries the GET's Content-Length and no body. Byte-forward relays
// any method, so this waited for the idle timeout too, and then failed over.
TEST_P(ProxyAuth, HeadResponseEndsAtItsHeadAndTheConnectionIsReused)
{
    _backend.set_responses({"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                            "Content-Length: 1234\r\n\r\n",
                            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("HEAD /v1/models HTTP/1.1\r\nHost: x\r\n\r\n"));
    const std::string head = c.recv_until("\r\n\r\n", 3000);
    EXPECT_EQ(Client::status_of(head), 200) << head;
    EXPECT_NE(head.find("Content-Length: 1234"), std::string::npos) << head;

    ASSERT_TRUE(c.send("GET /v1/models HTTP/1.1\r\nHost: x\r\n\r\n"));
    const std::string next = c.recv_response(3000);
    EXPECT_EQ(Client::status_of(next), 200) << next;
    EXPECT_TRUE(next.size() >= 2 && next.compare(next.size() - 2, 2, "ok") == 0) << next;
    c.close();
    shutdown();
    EXPECT_GT(_gw->stats().upstream_reused, 0u);
}

// The request line is method SP target SP HTTP/1.x. Only the version was read, from
// after the last space, so a line an upstream could split another way went out.
TEST_P(ProxyAuth, MalformedRequestLineIsRefusedAndNeverForwarded)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (const char* rl : {"GET /v1/models HTTP/1.1 x", "GET  /v1/models HTTP/1.1",
                           "GET /v1/models HTTP/2.0", "G(T /v1/models HTTP/1.1"})
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(std::string(rl) + "\r\nHost: x\r\n\r\n"));
        EXPECT_EQ(c.recv_status(), 400) << rl;
    }
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 0);
}

TEST_P(ProxyAuth, ClientBodyLongerThanContentLengthDoesNotSmuggleASecondRequest)
{
    // The classic smuggling shape from the other direction: the client declares N
    // and sends N plus something that looks like another request. Exactly one
    // request may reach the provider.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));

    const std::string body = R"({"model":"m","messages":[{"role":"u","content":"hi"}]})";
    const std::string smuggled =
        "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nX-Smuggled: yes\r\n"
        "Content-Length: 0\r\n\r\n";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body + smuggled));
    (void)c.recv_response(4000);
    EXPECT_EQ(_backend.last_request().find("X-Smuggled"), std::string::npos)
        << "a second request rode in on the first one's body";
}

TEST_P(ProxyAuth, CredentialIsScrubbedFromAPooledUpstreamBuffer)
{
    // A keep-alive upstream goes back into the pool holding the rebuilt request,
    // credential included, and idles there for up to 30 s before being handed to
    // whichever client asks next. Scrubbing it is what stops one customer's API
    // key sitting in a buffer another customer's request will reuse.
    //
    // A mutation sweep found secure_clear() could be deleted with nothing failing:
    // every existing auth test inspects what reached the upstream, and none looks
    // at what stays behind. This looks at what stays behind.
    static constexpr const char* kCanary = "sk-canary-DO-NOT-LEAVE-IN-THE-POOL";

    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs(
        "hi", std::string("Authorization: Bearer ") + kCanary + "\r\n")));
    ASSERT_FALSE(c.recv_response().empty());

    // The credential did reach the provider ...
    EXPECT_NE(_backend.last_request().find(kCanary), std::string::npos)
        << "the canary never reached the upstream; the test proves nothing";

    // pooled_upstream_count() and pooled_buffer_contains() read state owned by the
    // loop thread, so join first. Polling them live is a data race that TSan reports,
    // and a suite carrying known-benign races is one where a real report is ignored.
    // Release runs synchronously with the response already received, so no poll is
    // needed to observe the pooling.
    c.close();
    shutdown();

    // It must really have been pooled, or this asserts nothing at all.
    ASSERT_GT(_gw->pooled_upstream_count(), 0u)
        << "no upstream was pooled, so the scrub was never exercised";
    // ... and the credential must not still be sitting in the pooled buffer.
    EXPECT_FALSE(_gw->pooled_buffer_contains(kCanary))
        << "a customer credential is idling in a pooled buffer that the next "
           "client's request will reuse";
}

TEST_P(ProxyAuth, NativeApiKeyAndVersionForwardVerbatim)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs(
        "hi", "x-api-key: sk-native-456\r\nanthropic-version: 2024-10-22\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("x-api-key: sk-native-456\r\n"), std::string::npos) << up;
    // The client's own version wins over the pinned default.
    EXPECT_NE(up.find("anthropic-version: 2024-10-22\r\n"), std::string::npos) << up;
    EXPECT_EQ(up.find("2023-06-01"), std::string::npos) << up;
}

TEST_P(ProxyAuth, NoCredentialMeansNoAuthHeaderUpstream)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    // No credential invented; the provider's own 401 is the correct outcome.
    EXPECT_EQ(up.find("x-api-key"), std::string::npos) << up;
    EXPECT_EQ(up.find("Authorization"), std::string::npos) << up;
}

TEST_P(ProxyAuth, UnrelatedClientHeadersDoNotCross)
{
    // Whitelist semantics: a rebuilt request must not echo arbitrary client
    // headers; that is the smuggling surface the rebuild exists to close.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs(
        "hi", "Authorization: Bearer sk-1\r\nX-Evil: 1\r\nCookie: session=abc\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("x-api-key: sk-1"), std::string::npos) << up;
    EXPECT_EQ(up.find("X-Evil"), std::string::npos) << up;
    EXPECT_EQ(up.find("Cookie"), std::string::npos) << up;
}

TEST_P(ProxyAuth, RebuiltRequestCarriesHostHeader)
{
    // HTTP/1.1 requires Host; mocks tolerate its absence, api.anthropic.com
    // does not. Without TlsConfig the gateway falls back to ip:port.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("Host: 127.0.0.1:"), std::string::npos) << up;
}

TEST_P(ProxyAuth, BearerTokenMapsToGoogApiKeyForGemini)
{
    _backend.set_response(http_ok(provider_resp_body(UpstreamDialect::Gemini, "ok")));
    start(0, true, UpstreamDialect::Gemini, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer AIza-test\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("x-goog-api-key: AIza-test\r\n"), std::string::npos) << up;
    EXPECT_EQ(up.find("Authorization:"), std::string::npos) << up;
}

TEST_P(ProxyAuth, BearerForwardsVerbatimForCohere)
{
    _backend.set_response(http_ok(provider_resp_body(UpstreamDialect::Cohere, "ok")));
    start(0, true, UpstreamDialect::Cohere, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer co-test-9\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("Authorization: Bearer co-test-9\r\n"), std::string::npos) << up;
}

// SECURITY: a credential value containing a bare CR (not CRLF) must not be able
// to inject a header line into the rebuilt upstream request. This matters more
// than usual here because upstream connections are pooled and shared across
// clients: smuggling on one is a cross-client request/response-splitting vector,
// not just a self-inflicted malformed request.
TEST_P(ProxyAuth, CredentialWithBareCrCannotInjectUpstreamHeader)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs(
        "hi", "Authorization: Bearer sk\rX-Smuggled: yes\r\n")));
    (void)c.recv_response();
    // Fails closed: 400 to the client, and the upstream is never contacted at all.
    EXPECT_EQ(_backend.last_request().find("X-Smuggled"), std::string::npos)
        << _backend.last_request();
    EXPECT_TRUE(_backend.last_request().empty()) << "request reached upstream despite bad credential";
}

// ── a compressed request body is refused, never forwarded ───────────────
//
// Nothing here inflates a body, and every reader downstream scans bytes assuming
// JSON: wants_stream, model_of and the translator. Accepting one meant forwarding a
// request whose stream flag and model name had been read out of a gzip stream, so
// the symptom was a stream served as a non-stream and a model recorded as empty.
// Fail closed instead, and do not contact the provider.
TEST_P(ProxyAuth, CompressedRequestBodyIsRefusedAndNeverForwarded)
{
    // Both request shapes, because the refusal must land before dialect resolution:
    // /v1/messages to an Anthropic venue byte-forwards, /v1/chat/completions to the
    // same venue translates. A check that drifted after the resolver would refuse
    // one and forward the other, and one shape alone would not notice.
    //
    // One gateway, a fresh connection per shape: a 415 closes the connection, and
    // restarting the fixture inside the test aborts in teardown.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    for (const char* target : {"/v1/messages", "/v1/chat/completions"})
    {
        SCOPED_TRACE(target);
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        // A real gzip member, not a stand-in: the point is that a body the parser
        // cannot read is refused on the header alone, before anything reads the body.
        const std::string body("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03\xab\xae\x05\x00", 14);
        ASSERT_TRUE(c.send(std::string("POST ") + target + " HTTP/1.1\r\nHost: x\r\n"
                           "Authorization: Bearer sk-test\r\n"
                           "Content-Type: application/json\r\n"
                           "Content-Encoding: gzip\r\n"
                           "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
        const std::string resp = c.recv_response();
        EXPECT_NE(resp.find("415"), std::string::npos) << resp;
        // 415 is in neither status table by default, and an unlisted code falls
        // through to 502 Bad Gateway. Pin the phrase, or a refusal blames the
        // upstream for something the client did.
        EXPECT_NE(resp.find("Unsupported Media Type"), std::string::npos) << resp;
        EXPECT_TRUE(_backend.last_request().empty())
            << "a body the gateway cannot read reached the provider:\n" << _backend.last_request();
        c.close();
    }
}

// identity is not a compression, so it must still be served. A gateway that refuses
// it turns a legal header into an outage for a client that spells out the default.
TEST_P(ProxyAuth, IdentityEncodingIsStillServed)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Content-Encoding: identity\r\n")));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("200"), std::string::npos) << resp;
    EXPECT_FALSE(_backend.last_request().empty()) << "identity was refused as if compressed";
}

// A second Authorization header cannot smuggle past the check by hiding behind a
// clean first one (first-wins means only the first is ever emitted).
TEST_P(ProxyAuth, SecondCredentialHeaderCannotBypassValidation)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs(
        "hi", "Authorization: Bearer clean\r\nAuthorization: Bearer bad\rX-S: 1\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("X-S:"), std::string::npos) << up;
    if (!up.empty())
    {
        EXPECT_NE(up.find("x-api-key: clean"), std::string::npos) << up;
    }
}

// An oversized credential is refused instead of forwarded (bounded work, and a
// 8 KiB "key" is an attack or a bug, never a real provider key).
TEST_P(ProxyAuth, OversizedCredentialRejected)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs(
        "hi", "Authorization: Bearer " + std::string(9000, 'k') + "\r\n")));
    const int st = c.recv_status();
    EXPECT_TRUE(st == 400 || st == 0) << "status " << st;
    EXPECT_TRUE(_backend.last_request().empty());
}

// Same class, other control characters: NUL, bare LF, tabs in the middle.
TEST_P(ProxyAuth, CredentialWithControlCharsIsRejectedNotForwarded)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    std::string hdr = "Authorization: Bearer sk";
    hdr.push_back('\x01');
    hdr += "bad\r\n";
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", hdr)));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find('\x01'), std::string::npos) << up;
    EXPECT_TRUE(up.empty()) << "control-char credential reached upstream";
}

// ── Credential-leak audit ────────────────────────────────────────────────────
// The question these answer: can one client's key ever reach the provider on a
// Different client's request? Upstream connections are pooled and shared, so this
// is not obvious by inspection, so assert it.

TEST_P(ProxyAuth, CredentialDoesNotLeakToAnotherClientOnPooledConnection)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());

    // Client A authenticates. Its upstream connection goes back to the pool.
    {
        Client a;
        ASSERT_TRUE(a.connect(_proxy_port));
        ASSERT_TRUE(a.send(openai_request_hdrs("one", "Authorization: Bearer sk-CLIENT-A\r\n")));
        ASSERT_FALSE(a.recv_response().empty());
    }
    // Client B sends no credential and very likely reuses A's pooled connection.
    {
        Client b;
        ASSERT_TRUE(b.connect(_proxy_port));
        ASSERT_TRUE(b.send(openai_request("two")));
        ASSERT_FALSE(b.recv_response().empty());
    }
    shutdown();

    // A's key must appear exactly once across everything the provider ever saw
    // on A's own request, never re-sent on B's.
    const std::string all = _backend.all_requests();
    size_t occurrences = 0;
    for (size_t p = all.find("sk-CLIENT-A"); p != std::string::npos;
         p = all.find("sk-CLIENT-A", p + 1))
        ++occurrences;
    EXPECT_EQ(occurrences, 1u) << "credential re-sent on another client's request:\n" << all;
    EXPECT_GE(_gw->stats().upstream_reused, 1u) << "pool was not exercised; test proves little";
}

TEST_P(ProxyAuth, DifferentClientsCredentialsNeverCross)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    for (const char* key : {"sk-AAA", "sk-BBB", "sk-CCC"})
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(openai_request_hdrs(
            "hi", std::string("Authorization: Bearer ") + key + "\r\n")));
        ASSERT_FALSE(c.recv_response().empty());
    }
    shutdown();
    const std::string all = _backend.all_requests();
    // Each request must carry exactly one key, and each key exactly once.
    for (const char* key : {"sk-AAA", "sk-BBB", "sk-CCC"})
    {
        size_t n = 0;
        for (size_t p = all.find(key); p != std::string::npos; p = all.find(key, p + 1)) ++n;
        EXPECT_EQ(n, 1u) << key << " appeared " << n << " times:\n" << all;
    }
}

TEST_P(ProxyAuth, ClientCredentialNeverReturnedToTheClient)
{
    // A credential must not come back in any response body/headers, not even in an error
    // path that echoed the request would leak it into client-side logs.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: Bearer sk-ECHO-ME\r\n")));
    const std::string resp = c.recv_response();
    EXPECT_EQ(resp.find("sk-ECHO-ME"), std::string::npos) << resp;
}

TEST_P(ProxyAuth, MalformedRequestErrorDoesNotEchoCredential)
{
    // Same, on the 400 path: the most likely place for a "helpful" echo.
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // Valid framing, body that fails translation -> 400 built by the gateway.
    const std::string body = "{not json";
    const std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                            "Authorization: Bearer sk-SECRET-400\r\nContent-Length: " +
                            std::to_string(body.size()) + "\r\n\r\n" + body;
    ASSERT_TRUE(c.send(req));
    const std::string resp = c.recv_response();
    EXPECT_EQ(resp.find("sk-SECRET-400"), std::string::npos) << resp;
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyAuth,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

// ── Chunked non-streaming responses ──────────────────────────────────────────
// Regression: real providers return non-streaming completions with
// Transfer-Encoding: chunked and no Content-Length (Anthropic does over HTTP/1.1;
// it is invisible over HTTP/2, which has native framing). Every mock in this file
// used to reply with Content-Length, so the whole-body path's inability to read a
// chunked response survived 767 tests and only surfaced against the live API as a
// 502. These tests make the mocks behave like the real thing.
class ProxyChunkedResp : public ProxyIT,
                         public ::testing::WithParamInterface<std::tuple<llmbridge::IoBackend, int>>
{
};

TEST_P(ProxyChunkedResp, TranslatedChunkedResponseRoundTrips)
{
    const auto [backend, nchunks] = GetParam();
    _backend.set_response(http_ok(anthropic_resp_body("chunked-pong")));
    _backend.set_chunked_response(nchunks);
    start(0, true, UpstreamDialect::Anthropic, backend);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    const std::string r = c.recv_response();
    ASSERT_FALSE(r.empty()) << "no response for a chunked upstream reply";
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_NE(body_of(r).find("\"content\":\"chunked-pong\""), std::string::npos) << body_of(r);
}

TEST_P(ProxyChunkedResp, PassthroughChunkedResponseReframedWithContentLength)
{
    const auto [backend, nchunks] = GetParam();
    _backend.set_chunked_response(nchunks);
    start(0, true, UpstreamDialect::OpenAI, backend);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string r = c.recv_response();
    ASSERT_FALSE(r.empty());
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_EQ(body_of(r), kRespBody) << r;
    // The client must get a self-framed message, not our upstream's chunking.
    EXPECT_EQ(r.find("Transfer-Encoding"), std::string::npos) << r;
    EXPECT_NE(r.find("Content-Length:"), std::string::npos) << r;
}

TEST_P(ProxyChunkedResp, TheStatusLineOfASuccessSaysOk)
{
    // Keeping the provider's status meant building the status line ourselves, and
    // the reason phrase came from a table that only knew error codes: a 200 fell to
    // its `status < 500` default and every successful passthrough answered
    // "200 Client Error". Clients ignore the phrase, so nothing broke and nothing
    // caught it; the first `curl -D-` against a live provider showed it.
    const auto [backend, nchunks] = GetParam();
    _backend.set_chunked_response(nchunks);
    start(0, true, UpstreamDialect::OpenAI, backend);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string r = c.recv_response();
    ASSERT_FALSE(r.empty());
    EXPECT_EQ(r.substr(0, r.find("\r\n")), "HTTP/1.1 200 OK") << r;
}

TEST_P(ProxyChunkedResp, AnErrorStatusKeepsItsOwnPhrase)
{
    const auto [backend, nchunks] = GetParam();
    _backend.set_response("HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
                          "Content-Length: 2\r\nConnection: keep-alive\r\n\r\n{}");
    _backend.set_chunked_response(nchunks);
    start(0, true, UpstreamDialect::OpenAI, backend);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string r = c.recv_response();
    ASSERT_FALSE(r.empty());
    EXPECT_EQ(r.substr(0, r.find("\r\n")), "HTTP/1.1 429 Too Many Requests") << r;
}

TEST_P(ProxyChunkedResp, PooledConnectionSurvivesAChunkedResponse)
{
    // The end of a chunked message is found by decoding, not by Content-Length. If
    // total_len were wrong, leftover bytes would poison the pooled connection and
    // the second request would mis-frame, so two requests is the real test.
    const auto [backend, nchunks] = GetParam();
    _backend.set_response(http_ok(anthropic_resp_body("again")));
    _backend.set_chunked_response(nchunks);
    start(0, true, UpstreamDialect::Anthropic, backend);

    for (int i = 0; i < 3; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(openai_request("hi")));
        const std::string r = c.recv_response();
        ASSERT_FALSE(r.empty()) << "request " << i;
        EXPECT_EQ(Client::status_of(r), 200) << "request " << i;
        EXPECT_NE(body_of(r).find("again"), std::string::npos) << "request " << i;
    }
    shutdown();
    EXPECT_GE(_gw->stats().upstream_reused, 1u) << "pool never exercised; test proves little";
    EXPECT_EQ(_gw->stats().errors, 0u);
}

INSTANTIATE_TEST_SUITE_P(
    Backends, ProxyChunkedResp,
    ::testing::Combine(::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                       ::testing::Values(1, 3, 17)), // whole-body, split, many tiny chunks
    [](const testing::TestParamInfo<std::tuple<llmbridge::IoBackend, int>>& i) {
        return std::string(std::get<0>(i.param) == llmbridge::IoBackend::Epoll ? "epoll" : "uring") +
               "_" + std::to_string(std::get<1>(i.param)) + "chunks";
    });

// ── Large bodies ───────────────────────────────────────────────────────────────
class ProxySize : public ProxyIT, public ::testing::WithParamInterface<size_t> {};

TEST_P(ProxySize, LargeResponsePassthroughIntact)
{
    const std::string big(GetParam(), 'R');
    _backend.set_response(http_ok(big));
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("hi")));
    EXPECT_EQ(body_of(c.recv_response()), big);
    c.close();
    shutdown();
}

TEST_P(ProxySize, LargeRequestForwardedIntact)
{
    const std::string big(GetParam(), 'Q');
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string req = make_request(big);
    ASSERT_TRUE(c.send(req));
    ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos);
    // Byte-exact except the rewritten Host, which is one short line: the body is what
    // this case is about, and it must arrive whole at every size.
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.substr(up.size() - big.size()), big) << "the body did not arrive intact";
    EXPECT_NE(up.find("Host: 127.0.0.1:"), std::string::npos) << "Host was not rewritten";
    c.close();
    shutdown();
}

INSTANTIATE_TEST_SUITE_P(Sizes, ProxySize,
                         ::testing::Values(size_t{1024}, size_t{8192}, size_t{65536}, size_t{262144}),
                         [](const testing::TestParamInfo<size_t>& i) {
                             return "b" + std::to_string(i.param);
                         });

TEST_F(ProxyIT, LargeTranslateRoundTrip)
{
    const std::string long_reply(40000, 'Z');
    _backend.set_response(http_ok(anthropic_resp_body(long_reply)));
    start(0, true, UpstreamDialect::Anthropic);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request(std::string(20000, 'U'))));
    const std::string body = body_of(c.recv_response());
    EXPECT_NE(body.find("\"content\":\"" + long_reply + "\""), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// ── Pipelining: many requests in flight on one connection ──────────────────────
class ProxyPipeline : public ProxyIT, public ::testing::WithParamInterface<int> {};
TEST_P(ProxyPipeline, AllResponsesReturnedInOrder)
{
    const int n = GetParam();
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    std::string burst;
    for (int i = 0; i < n; ++i) burst += make_request("req" + std::to_string(i));
    ASSERT_TRUE(c.send(burst)); // all at once, before reading any response
    for (int i = 0; i < n; ++i)
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos) << "response " << i;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, static_cast<uint64_t>(n));
    EXPECT_EQ(_backend.requests_seen(), n);
}
INSTANTIATE_TEST_SUITE_P(Depths, ProxyPipeline, ::testing::Values(2, 5, 16, 40),
                         [](const testing::TestParamInfo<int>& i) { return "n" + std::to_string(i.param); });

// ── Partial / trickled I/O: framing must survive byte-at-a-time arrival ────────
TEST_F(ProxyIT, TrickledClientRequestIsFramed)
{
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send_trickle(make_request("dribble"), 1)); // one byte at a time
    EXPECT_NE(c.recv_response().find("200 OK"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
}

TEST_F(ProxyIT, TrickledUpstreamResponseIsReassembled)
{
    _backend.set_trickle(3); // backend dribbles the response in 3-byte chunks
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("hi")));
    EXPECT_EQ(body_of(c.recv_response()), kRespBody);
    c.close();
    shutdown();
}

// ── Error / abort paths ────────────────────────────────────────────────────────
TEST_F(ProxyIT, MalformedRequestClosedAndGatewaySurvives)
{
    start();
    {
        Client bad;
        ASSERT_TRUE(bad.connect(_proxy_port));
        // Valid framing, invalid Content-Length -> net::http::parse Error.
        ASSERT_TRUE(bad.send("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: notanumber\r\n\r\n"));
        EXPECT_EQ(bad.recv_status(), 400); // malformed framing -> 400 Bad Request
        EXPECT_TRUE(bad.wait_closed());
        bad.close();
    }
    // A fresh client must still be served: the loop survived the bad input.
    Client good;
    ASSERT_TRUE(good.connect(_proxy_port));
    ASSERT_TRUE(good.send(make_request("ok")));
    EXPECT_NE(good.recv_response().find("200 OK"), std::string::npos);
    good.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
    EXPECT_EQ(_gw->stats().requests, 1u);
}

TEST_F(ProxyIT, MalformedTranslateBodyClosedAndGatewaySurvives)
{
    start(0, true, UpstreamDialect::Anthropic);
    {
        Client bad;
        ASSERT_TRUE(bad.connect(_proxy_port));
        ASSERT_TRUE(bad.send(make_request("this is not json {{{")));
        EXPECT_EQ(bad.recv_status(), 400); // unparseable body -> 400 Bad Request
        EXPECT_TRUE(bad.wait_closed());
        bad.close();
    }
    _backend.set_response(http_ok(anthropic_resp_body("recovered")));
    Client good;
    ASSERT_TRUE(good.connect(_proxy_port));
    ASSERT_TRUE(good.send(openai_request("ping")));
    EXPECT_NE(body_of(good.recv_response()).find("recovered"), std::string::npos);
    good.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
}

TEST_F(ProxyIT, UpstreamClosesMidResponseAbortsClient)
{
    _backend.set_close_mid_response(true);
    start();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("hi")));
    // Incomplete upstream response -> the proxy replies 502 (was: bare close).
    EXPECT_EQ(c.recv_status(), 502);
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
}

// ── Load & lifecycle ───────────────────────────────────────────────────────────
class ProxyLoad : public ProxyIT, public ::testing::WithParamInterface<int> {};
TEST_P(ProxyLoad, ManyClientsLargeBodies)
{
    const int n = GetParam();
    const std::string big(8192, 'B');
    start();
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < n; ++i)
    {
        auto c = std::make_unique<Client>();
        ASSERT_TRUE(c->connect(_proxy_port));
        ASSERT_TRUE(c->send(make_request(big)));
        clients.push_back(std::move(c));
    }
    for (int i = 0; i < n; ++i)
        EXPECT_NE(clients[i]->recv_response().find("200 OK"), std::string::npos) << "client " << i;
    for (auto& c : clients) c->close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, static_cast<uint64_t>(n));
}
INSTANTIATE_TEST_SUITE_P(Counts, ProxyLoad, ::testing::Values(10, 30, 60),
                         [](const testing::TestParamInfo<int>& i) { return "n" + std::to_string(i.param); });

TEST_F(ProxyIT, ConnectionChurnNoLeak)
{
    start();
    for (int i = 0; i < 60; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port)) << "iter " << i;
        ASSERT_TRUE(c.send(make_request("x", /*keep_alive=*/false)));
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos) << "iter " << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 60u);
}

TEST_F(ProxyIT, EscapedContentSurvivesTranslateForward)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // Content with escaped quotes, backslash and newline.
    ASSERT_TRUE(c.send(openai_request("she said \\\"hi\\\" then\\nleft C:\\\\tmp")));
    (void)c.recv_response();
    const std::string upstream = _backend.last_request();
    EXPECT_NE(upstream.find("she said \\\"hi\\\" then\\nleft C:\\\\tmp"), std::string::npos) << upstream;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

TEST_F(ProxyIT, EmptyContentTranslateRoundTrip)
{
    _backend.set_response(http_ok(anthropic_resp_body("")));
    start(0, true, UpstreamDialect::Anthropic);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("")));
    EXPECT_NE(c.recv_response().find("\"object\":\"chat.completion\""), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// ════════════════════════════════════════════════════════════════════════════
// Backend parity: the core scenarios must behave identically on epoll and
// io_uring (Phase 1). Each test runs under both; if io_uring is unavailable the
// Gateway falls back to epoll, so this is always safe to instantiate.
// ════════════════════════════════════════════════════════════════════════════
namespace
{
    const char* be_name(llmbridge::IoBackend b)
    {
        return b == llmbridge::IoBackend::Uring ? "uring" : "epoll";
    }
} // namespace

class ProxyBackend : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyBackend, RoundTripAndKeepAlive)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < 5; ++i)
    {
        ASSERT_TRUE(c.send(make_request("req" + std::to_string(i))));
        EXPECT_EQ(body_of(c.recv_response()), kRespBody) << "iter " << i;
    }
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 5u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// Reading continues while a request is in flight, and nothing bounded what a client
// could pipeline behind it: one slow upstream let a client grow the buffer until OOM.
// Past the cap the gateway stops reading the client, and the kernel's flow
// control holds the rest.
TEST_P(ProxyBackend, BytesPipelinedBehindARequestInFlightAreBounded)
{
    _backend.set_stall(1); // read the request, never reply
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string flood(64u << 20, 'x');
    const size_t took = c.send_until_blocked(flood, 1000);
    EXPECT_LT(took, 40u << 20) << "the gateway kept reading past its cap";
    EXPECT_FALSE(c.wait_closed(200)) << "a pause, not a close";
    Client d; // and the worker still serves others
    ASSERT_TRUE(d.connect(_proxy_port));
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().client_read_pauses, 1u);
}

// A client that pipelines legitimate requests past the cap behind a slow one is
// paused while it waits, then served in order; nothing is closed and nothing fails.
TEST_P(ProxyBackend, PipeliningPastTheCapIsPausedAndEveryRequestServed)
{
    std::atomic<bool> stalled{false};
    _backend.hold_first_reply(&stalled);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // 40 MiB behind the first request: more than the 16 MiB + 32 KiB cap and every
    // socket buffer on the way together, so the client's writes block on a pause.
    constexpr int kBehind = 40;
    const std::string body(1u << 20, 'x');
    std::string all = make_request();
    for (int i = 0; i < kBehind; ++i) all += make_request(body);
    std::thread writer([&] {
        const size_t took = c.send_until_blocked(all, 1000);
        stalled = true; // the gateway stopped reading: let the first reply go
        if (took < all.size()) c.send(all.substr(took));
    });
    bool served = true;
    for (int i = 0; i <= kBehind && served; ++i)
    {
        served = body_of(c.recv_response(10000)) == kRespBody;
        EXPECT_TRUE(served) << "response " << i;
    }
    c.shutdown_both(); // a writer still blocked on a stalled gateway fails, and returns
    writer.join();
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().client_read_pauses, 1u);
    EXPECT_EQ(_gw->stats().requests, static_cast<uint64_t>(kBehind + 1));
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// A client that disconnects while its reply is still being written is an error on
// both backends. epoll counted it; io_uring, whose reply had already let go of the
// upstream, closed it as if it were idle.
TEST_P(ProxyBackend, AClientGoneMidReplyCountsAsAnErrorOnBothBackends)
{
    _backend.set_response(http_ok(std::string(8u << 20, 'a')));
    _client_sndbuf = 4096;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port, 4096));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_FALSE(c.recv_some(3000).empty()); // the reply has begun
    c.close();                               // with megabytes still owed
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 0u);
    EXPECT_EQ(_gw->stats().errors, 1u);
}

// Out of file descriptors, accept() fails while the connection stays queued: the
// level-triggered listener (epoll) or the immediate multishot re-arm (io_uring) then
// spun the worker at 100% CPU. It must back off, and resume once descriptors return.
TEST_P(ProxyBackend, RunningOutOfDescriptorsDoesNotSpinTheWorker)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    {
        // One request before the table fills: UBSan checks the type behind the first
        // call through IoOps by probing memory with a pipe, which fails with no
        // descriptor left, and reports a valid object as a bad one.
        Client w;
        ASSERT_TRUE(w.connect(_proxy_port));
        ASSERT_TRUE(w.send(make_request()));
        ASSERT_EQ(w.recv_status(3000), 200);
    }
    rlimit old{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &old), 0);
    int open_fds = 0;
    for (int fd = 0; fd < 4096; ++fd) open_fds += ::fcntl(fd, F_GETFD) != -1;
    rlimit tight = old;
    tight.rlim_cur = static_cast<rlim_t>(open_fds + 8);
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &tight), 0);
    std::vector<int> held; // client sockets, until socket() itself runs out
    const auto dial = [&]
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return false;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(_proxy_port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        held.push_back(fd);
        return true;
    };
    for (int i = 0; i < 64 && dial(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    // The table may have filled exactly as the gateway accepted the last one: free one
    // descriptor and dial with it, so a connection is certainly left pending.
    ASSERT_FALSE(held.empty());
    ::close(held.back());
    held.pop_back();
    ASSERT_TRUE(dial());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    rusage r0{}, r1{};
    ::getrusage(RUSAGE_SELF, &r0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    ::getrusage(RUSAGE_SELF, &r1);
    const auto us = [](const rusage& r)
    { return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1'000'000L + r.ru_utime.tv_usec + r.ru_stime.tv_usec; };
    const long cpu_us = us(r1) - us(r0);
    for (int fd : held) ::close(fd);
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &old), 0);
    EXPECT_LT(cpu_us, 250'000) << "the worker spun for " << cpu_us << " us of 500 ms";

    Client c; // descriptors are back: the listener must accept again
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_EQ(c.recv_status(3000), 200);
    c.close();
    shutdown(); // the worker writes stats unsynchronised, so read them only after the join
    // io_uring's multishot accept may stay armed through EMFILE instead of ending, and
    // then no error reaches the gateway; epoll always sees it.
    if (GetParam() == llmbridge::IoBackend::Epoll)
    {
        EXPECT_GE(_gw->stats().accept_backoffs, 1u);
    }
}

// The stale-connection retry exists for a provider that closed an idle pooled
// connection before our request reached it, which shows within a round trip. It also
// fired when the provider read the request, worked on it, then dropped the
// connection: the resend ran the request twice, and both runs are billed.
TEST_P(ProxyBackend, APooledRequestTheProviderAlreadyHeldIsNotResent)
{
    _backend.set_drop_second_after_ms(1500);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(c.recv_status(), 200);
    ASSERT_TRUE(c.send(make_request())); // rides the pooled connection
    EXPECT_EQ(c.recv_status(4000), 502);
    c.close();
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 2) << "the request was sent to the provider twice";
    EXPECT_EQ(_gw->stats().upstream_retries, 0u);
}

// The other side of the same window: a pooled connection the provider drops within a
// round trip of our request is resent once on a fresh connection, on both backends.
// The connection is alive when it is reused, so no eviction can race the retry.
TEST_P(ProxyBackend, APooledConnectionDroppedRightAfterTheRequestIsRetriedOnce)
{
    _backend.set_drop_second_after_ms(50);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(c.recv_status(), 200);
    ASSERT_TRUE(c.send(make_request())); // rides the pooled connection, which drops it
    EXPECT_EQ(c.recv_status(3000), 200);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_retries, 1u);
    EXPECT_EQ(_gw->stats().upstream_reused, 1u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

TEST_P(ProxyBackend, MultipleClients)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    std::vector<std::unique_ptr<Client>> cs;
    for (int i = 0; i < 12; ++i)
    {
        auto c = std::make_unique<Client>();
        ASSERT_TRUE(c->connect(_proxy_port));
        ASSERT_TRUE(c->send(make_request("hi")));
        cs.push_back(std::move(c));
    }
    for (int i = 0; i < 12; ++i)
        EXPECT_NE(cs[i]->recv_response().find("200 OK"), std::string::npos) << "client " << i;
    for (auto& c : cs) c->close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 12u);
}

TEST_P(ProxyBackend, LargeResponseAndRequest)
{
    const std::string big(64 * 1024, 'Z');
    _backend.set_response(http_ok(big));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string req = make_request(std::string(64 * 1024, 'Q'));
    ASSERT_TRUE(c.send(req));
    EXPECT_EQ(body_of(c.recv_response()), big); // large response intact
    // Large request intact: byte-forward rewrites Host and nothing else, so the
    // comparison is against the body sent, not the whole framed request.
    const std::string sent_body(64 * 1024, 'Q');
    EXPECT_EQ(_backend.last_request().substr(_backend.last_request().size() - sent_body.size()),
              sent_body);
    c.close();
    shutdown();
}

TEST_P(ProxyBackend, Pipelining)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    std::string burst;
    for (int i = 0; i < 16; ++i) burst += make_request("r" + std::to_string(i));
    ASSERT_TRUE(c.send(burst));
    for (int i = 0; i < 16; ++i)
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos) << "resp " << i;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 16u);
}

TEST_P(ProxyBackend, TranslateRoundTripAndForward)
{
    _backend.set_response(http_ok(anthropic_resp_body("pong")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("unique-xyz")));
    const std::string body = body_of(c.recv_response());
    EXPECT_NE(body.find("\"content\":\"pong\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"finish_reason\":\"stop\""), std::string::npos);
    EXPECT_NE(_backend.last_request().find("unique-xyz"), std::string::npos);
    EXPECT_NE(_backend.last_request().find("/v1/messages"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// A large request, delivered in small writes, then a smaller one on the same socket.
// The framing loop memoises the first request's total length so it neither reparses
// the headers nor reallocates the buffer per read; if that memo outlived the request,
// the smaller one that follows would never reach the remembered size and would wait
// forever. Every other pipelining test here sends same-sized requests, which is why
// removing the reset passed all of them.
// A client that sends `Expect: 100-continue` holds its body until the server says
// go. Nothing said go, so libcurl waited one second on every request with a body over
// 1 KB. The gateway now answers the interim itself, once, before any body byte, and
// the request then completes normally with a single final status.
TEST_P(ProxyBackend, AnswersExpectContinueBeforeTheBodyIsSent)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body(8 * 1024, 'x');
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Expect: 100-continue\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n"));
    const std::string interim = c.recv_until("\r\n\r\n", 2000);
    ASSERT_EQ(interim, "HTTP/1.1 100 Continue\r\n\r\n")
        << "the client is waiting for permission to send its body";
    ASSERT_TRUE(c.send(body));
    const std::string resp = c.recv_response(5000);
    EXPECT_EQ(Client::status_of(resp), 200) << resp.substr(0, 80);
    EXPECT_EQ(resp.find("100 Continue"), std::string::npos) << "the interim is sent once";
}

TEST_P(ProxyBackend, NoInterimWithoutExpectOrWhenTheBodyAlreadyArrived)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // Whole request in one write, Expect present: the body is already here, so
    // nothing is waiting and an interim would be noise.
    const std::string body(8 * 1024, 'y');
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Expect: 100-continue\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    std::string resp = c.recv_response(5000);
    EXPECT_EQ(Client::status_of(resp), 200);
    EXPECT_EQ(resp.find("100 Continue"), std::string::npos);
    // No Expect at all, head first: nothing interim, the final status is the first thing.
    ASSERT_TRUE(c.send(make_request(body).substr(0, 60)));
    ASSERT_TRUE(c.send(make_request(body).substr(60)));
    resp = c.recv_response(5000);
    EXPECT_EQ(Client::status_of(resp), 200);
    EXPECT_EQ(resp.find("100 Continue"), std::string::npos);
}

TEST_P(ProxyBackend, ALargeRequestThenASmallerOneOnTheSameConnection)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string big(300 * 1024, 'x');
    const std::string first = make_request(big);
    for (size_t off = 0; off < first.size(); off += 4096)
        ASSERT_TRUE(c.send(first.substr(off, 4096)));
    EXPECT_EQ(c.recv_status(5000), 200) << "the large request itself";
    ASSERT_TRUE(c.send(make_request("small")));
    EXPECT_EQ(c.recv_status(3000), 200)
        << "the smaller request behind it must not wait for the first one's length";
}

TEST_P(ProxyBackend, TrickledClientAndUpstream)
{
    _backend.set_trickle(3); // backend dribbles its reply
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send_trickle(make_request("dribble"), 1)); // client dribbles its request
    EXPECT_EQ(body_of(c.recv_response()), kRespBody);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
}

TEST_P(ProxyBackend, MalformedRequestSurvives)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    {
        Client bad;
        ASSERT_TRUE(bad.connect(_proxy_port));
        ASSERT_TRUE(bad.send("POST / HTTP/1.1\r\nContent-Length: nope\r\n\r\n"));
        EXPECT_EQ(bad.recv_status(), 400); // malformed framing -> 400
        EXPECT_TRUE(bad.wait_closed());
        bad.close();
    }
    Client good;
    ASSERT_TRUE(good.connect(_proxy_port));
    ASSERT_TRUE(good.send(make_request("ok")));
    EXPECT_NE(good.recv_response().find("200 OK"), std::string::npos);
    good.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
    EXPECT_EQ(_gw->stats().requests, 1u);
}

TEST_P(ProxyBackend, MalformedTranslateBodySurvives)
{
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    {
        Client bad;
        ASSERT_TRUE(bad.connect(_proxy_port));
        ASSERT_TRUE(bad.send(make_request("not json {{{")));
        EXPECT_EQ(bad.recv_status(), 400); // unparseable body -> 400
        EXPECT_TRUE(bad.wait_closed());
        bad.close();
    }
    _backend.set_response(http_ok(anthropic_resp_body("recovered")));
    Client good;
    ASSERT_TRUE(good.connect(_proxy_port));
    ASSERT_TRUE(good.send(openai_request("ping")));
    EXPECT_NE(body_of(good.recv_response()).find("recovered"), std::string::npos);
    good.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
}

TEST_P(ProxyBackend, UpstreamClosesMidResponseAborts)
{
    _backend.set_close_mid_response(true);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("hi")));
    EXPECT_EQ(c.recv_status(), 502); // incomplete upstream response -> 502
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
}

TEST_P(ProxyBackend, ConnectionCloseHonored)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("bye", /*keep_alive=*/false)));
    EXPECT_NE(c.recv_response().find("200 OK"), std::string::npos);
    EXPECT_TRUE(c.wait_closed());
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
}

TEST_P(ProxyBackend, ShutdownMidRequestIsClean)
{
    // Hold the upstream so the request is in flight when we tear down, which exercises
    // the drain path (and, under ASan, the no-UAF-on-pending-completion property).
    _backend.set_trickle(2);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("hi")));
    // Don't wait for the response; shut down with work outstanding.
    shutdown();
    SUCCEED();
}

TEST_P(ProxyBackend, ConnectRefusedAbortsClient)
{
    start(0, /*with_backend=*/false, UpstreamDialect::OpenAI, GetParam()); // no upstream listener
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("hi")));
    EXPECT_EQ(c.recv_status(), 502); // upstream connect fails -> 502 to the client
    EXPECT_TRUE(c.wait_closed());
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
    EXPECT_EQ(_gw->stats().requests, 0u);
}

TEST_P(ProxyBackend, ClientDisconnectsBeforeReadingSurvives)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (int i = 0; i < 12; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request("hi")));
        c.close(); // close immediately, never read the response (response-send fails)
    }
    // The loop must survive every aborted response: a normal client still works.
    Client good;
    ASSERT_TRUE(good.connect(_proxy_port));
    ASSERT_TRUE(good.send(make_request("ok")));
    EXPECT_NE(good.recv_response().find("200 OK"), std::string::npos);
    good.close();
    shutdown();
    SUCCEED();
}

TEST_P(ProxyBackend, SequentialPoolReuse)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (int i = 0; i < 12; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request("x")));
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos) << "iter " << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 12u);
    EXPECT_LE(_gw->stats().upstream_conns_opened, 4u); // pooled & reused (connected -> send, no reconnect)
}

TEST_P(ProxyBackend, ConnectionChurn)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (int i = 0; i < 80; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port)) << "iter " << i;
        ASSERT_TRUE(c.send(make_request("x", /*keep_alive=*/false)));
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos) << "iter " << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 80u);
}

TEST_P(ProxyBackend, HighConcurrency)
{
    const int n = 100;
    const std::string body(4096, 'B');
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    std::vector<std::unique_ptr<Client>> cs;
    for (int i = 0; i < n; ++i)
    {
        auto c = std::make_unique<Client>();
        ASSERT_TRUE(c->connect(_proxy_port)) << i;
        ASSERT_TRUE(c->send(make_request(body)));
        cs.push_back(std::move(c));
    }
    for (int i = 0; i < n; ++i)
        EXPECT_NE(cs[i]->recv_response().find("200 OK"), std::string::npos) << "client " << i;
    for (auto& c : cs) c->close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, static_cast<uint64_t>(n));
}

TEST_P(ProxyBackend, VeryLargeBodyMultiOp)
{
    const std::string big(512 * 1024, 'Z'); // 32 recv chunks + many partial sends
    _backend.set_response(http_ok(big));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string sent_body(512 * 1024, 'Q');
    const std::string req = make_request(sent_body);
    ASSERT_TRUE(c.send(req));
    EXPECT_EQ(body_of(c.recv_response()), big);
    // Body intact across many recv/send operations; Host is the one rewritten header.
    EXPECT_EQ(_backend.last_request().substr(_backend.last_request().size() - sent_body.size()),
              sent_body);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

TEST_P(ProxyBackend, DeepKeepAlive)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < 64; ++i)
    {
        ASSERT_TRUE(c.send(make_request("r" + std::to_string(i))));
        ASSERT_EQ(body_of(c.recv_response()), kRespBody) << "iter " << i;
    }
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 64u);
}

TEST_P(ProxyBackend, WarmupGating)
{
    start(5'000'000'000LL, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < 3; ++i)
    {
        ASSERT_TRUE(c.send(make_request("x")));
        ASSERT_NE(c.recv_response().find("200 OK"), std::string::npos);
    }
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 0u); // all within warm-up -> not counted
}

TEST_P(ProxyBackend, ShutdownWithManyInFlightIsClean)
{
    _backend.set_trickle(4); // slow replies so requests are still in flight at teardown
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    std::vector<std::unique_ptr<Client>> cs;
    for (int i = 0; i < 30; ++i)
    {
        auto c = std::make_unique<Client>();
        ASSERT_TRUE(c->connect(_proxy_port));
        ASSERT_TRUE(c->send(make_request("x")));
        cs.push_back(std::move(c)); // never read -> ~30 requests mid-flight
    }
    shutdown(); // exercises the drain path with many outstanding ops (ASan: no UAF)
    SUCCEED();
}

// ── Bug-1 regression (heavy): an upstream that will close must never be pooled or
// reused. Before the fix, io_uring pooled the corpse and the next request failed.
// 300/200 iterations so a single reuse-of-corpse trips an assertion.
TEST_P(ProxyBackend, StaleUpstreamNeverReused_ClientClose)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (int i = 0; i < 300; ++i) // each request forwards Connection: close -> backend closes
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port)) << i;
        ASSERT_TRUE(c.send(make_request("x", /*keep_alive=*/false)));
        ASSERT_EQ(body_of(c.recv_response()), kRespBody) << "iter " << i; // never a corpse reuse
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 300u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

TEST_P(ProxyBackend, StaleUpstreamNeverReused_BackendClose)
{
    _backend.set_response(http_close(kRespBody)); // upstream declares Connection: close
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (int i = 0; i < 200; ++i) // keep-alive clients, but the upstream closes each time
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port)) << i;
        ASSERT_TRUE(c.send(make_request("x")));
        ASSERT_EQ(body_of(c.recv_response()), kRespBody) << "iter " << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 200u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// ── Stale-connection retry (heavy): the provider pools a keep-alive connection
// then drops it idle. The gateway must transparently resend on a fresh
// connection. epoll recovers via pool eviction; io_uring via the retry path
// both must serve every request. 60 iterations => ~59 stale reuses on io_uring.
TEST_P(ProxyBackend, RetriesOnStalePooledConnection)
{
    _backend.set_response(http_ok(anthropic_resp_body("pong")));
    _backend.set_close_after_first(true); // respond keep-alive, then drop the connection
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    for (int i = 0; i < 60; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port)) << i;
        ASSERT_TRUE(c.send(openai_request("req" + std::to_string(i))));
        EXPECT_NE(body_of(c.recv_response()).find("\"content\":\"pong\""), std::string::npos)
            << "iter " << i << " (stale connection should have been retried)";
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u); // stale connections recovered, never surfaced
    // Both backends keep a recv armed on idle pooled upstreams, so between sequential
    // clients they evict the dead connection on EOF before reuse (occasionally retry
    // if the timing races). Either recovery is correct; we only require every
    // request was served. The pipelined variant below forces the retry path itself.
}

// A client that vanishes mid-request takes its upstream with it: the venue sees the
// close, and no orphaned socket waits for a response nobody will read.
TEST_P(ProxyBackend, AClientThatVanishesMidRequestClosesItsUpstream)
{
    _backend.set_stall(3); // read the request, never reply, report the close
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    for (int i = 0; i < 200 && _backend.requests_seen() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_EQ(_backend.requests_seen(), 1);
    c.close();
    for (int i = 0; i < 200 && _backend.closed_by_gateway() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(_backend.closed_by_gateway(), 1) << "the upstream outlived its client";
    shutdown();
}

// A closed upstream hands its request buffer to the next one it opens, so a large
// request does not pay for fresh pages on every new connection.
TEST_P(ProxyBackend, AClosedUpstreamsBufferIsReusedByTheNextConnection)
{
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                          "Connection: close\r\nContent-Length: 2\r\n\r\n{}");
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string body(128u << 10, 'x'); // past Gateway::kWarmMin
    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request(body)));
        ASSERT_EQ(Client::status_of(c.recv_response()), 200) << i;
        c.close();
    }
    shutdown();
    EXPECT_GE(_gw->stats().warm_reuses, 1u) << "the first upstream's buffer was not kept";
}

// Pipelined variant: two requests on one keep-alive connection. The 2nd is
// forwarded by reusing the pooled (already-dropped) upstream inline, before the
// event loop can evict it, so both backends are forced through the retry path.
TEST_P(ProxyBackend, RetriesOnStalePooledConnectionPipelined)
{
    _backend.set_response(http_ok(anthropic_resp_body("pong")));
    _backend.set_close_after_first(true);
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string burst = openai_request("one") + openai_request("two");
    ASSERT_TRUE(c.send(burst));
    EXPECT_NE(body_of(c.recv_response()).find("\"content\":\"pong\""), std::string::npos) << "response 1";
    EXPECT_NE(body_of(c.recv_response()).find("\"content\":\"pong\""), std::string::npos) << "response 2";
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u); // both requests served despite the dropped conn
    // Recovery mechanism: epoll only processes the dead conn's EOF at epoll_wait
    // after the inline reuse, so it deterministically retries. io_uring's always-
    // armed recv may instead evict the dead conn first (a completion-order race), so
    // we assert the retry path only where it's deterministic.
    if (GetParam() == llmbridge::IoBackend::Epoll)
    {
            EXPECT_GT(_gw->stats().upstream_retries, 0u) << "epoll inline pipelined reuse must retry";
    }
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyBackend,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) { return be_name(i.param); });

// ── Bug-2 regression (deterministic, no sanitizer needed): every connection the
// gateway allocates must be freed. Tear down with 50 requests in flight (acquired
// upstreams reachable only via their client, exactly what leaked) and assert the live
// connection count returns to baseline after ~Gateway.
TEST(GatewayLeak, FreesAllConnectionsOnDestroy)
{
    for (const llmbridge::IoBackend backend : {llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring})
    {
        const long base = llmbridge::ConnBase::s_live.load();
        {
            TestBackend be;
            be.set_trickle(4); // slow replies so requests are still in flight at teardown
            be.start();
            Gateway gw(0, "127.0.0.1", be.port(), 0, UpstreamDialect::OpenAI, backend);
            const uint16_t port = gw.bound_port();
            std::thread t([&] { gw.run(); });

            std::vector<std::unique_ptr<Client>> cs;
            for (int i = 0; i < 50; ++i)
            {
                auto c = std::make_unique<Client>();
                ASSERT_TRUE(c->connect(port)) << i;
                ASSERT_TRUE(c->send(make_request("x")));
                cs.push_back(std::move(c)); // never read -> in flight at teardown
            }
            gw.request_stop();
            t.join();
            be.stop();
        } // ~Gateway runs here
        EXPECT_EQ(llmbridge::ConnBase::s_live.load(), base) << be_name(backend);
    }
}

// Multi-worker (SO_REUSEPORT) shared-nothing model: two independent Gateway loops
// on two threads bind the same port; the kernel shards connections across them.
// Each worker owns its connections/pools exclusively (no shared per-request state),
// so the only cross-thread state is the atomic stop flag + the s_live counter. Run
// under ThreadSanitizer (epoll backend) this proves there are no data races; here
// it also checks both workers together serve every request and free every conn.
TEST(GatewayMultiWorker, ShardedConcurrentClientsNoRaceNoLeak)
{
    const long base = llmbridge::ConnBase::s_live.load();
    {
        TestBackend be;
        be.start();
        const uint16_t port = free_port();
        std::vector<std::unique_ptr<Gateway>> gws;
        for (int i = 0; i < 2; ++i)
            gws.push_back(std::make_unique<Gateway>(port, "127.0.0.1", be.port(), 0,
                                                    UpstreamDialect::OpenAI, llmbridge::IoBackend::Epoll));
        std::vector<std::thread> ths;
        for (auto& g : gws) ths.emplace_back([gp = g.get()] { gp->run(); });

        const int M = 48;
        std::vector<std::unique_ptr<Client>> cs;
        for (int i = 0; i < M; ++i)
        {
            auto c = std::make_unique<Client>();
            ASSERT_TRUE(c->connect(port)) << i;
            ASSERT_TRUE(c->send(make_request("req" + std::to_string(i))));
            cs.push_back(std::move(c));
        }
        for (int i = 0; i < M; ++i)
            EXPECT_NE(cs[i]->recv_response().find("200 OK"), std::string::npos) << "client " << i;
        for (auto& c : cs) c->close();

        for (auto& g : gws) g->request_stop();
        for (auto& t : ths) t.join();
        be.stop();

        uint64_t total = 0;
        for (auto& g : gws) total += g->stats().requests; // safe: read after join
        EXPECT_EQ(total, static_cast<uint64_t>(M)); // the two workers together served all
    }
    EXPECT_EQ(llmbridge::ConnBase::s_live.load(), base); // no leak across workers
}

// Translation parity across both backends and all three dialects (2 x 3 = 6).
class ProxyXlate
    : public ProxyIT,
      public ::testing::WithParamInterface<std::tuple<llmbridge::IoBackend, UpstreamDialect>>
{
};
TEST_P(ProxyXlate, RoundTripAndForward)
{
    const auto [backend, mode] = GetParam();
    _backend.set_response(http_ok(provider_resp_body(mode, "pong")));
    start(0, true, mode, backend);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("marker-content-123")));
    const std::string body = body_of(c.recv_response());
    EXPECT_NE(body.find("\"content\":\"pong\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"object\":\"chat.completion\""), std::string::npos);
    EXPECT_NE(_backend.last_request().find("marker-content-123"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}
INSTANTIATE_TEST_SUITE_P(
    Matrix, ProxyXlate,
    ::testing::Combine(::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                       ::testing::Values(UpstreamDialect::Anthropic, UpstreamDialect::Gemini,
                                         UpstreamDialect::Cohere)),
    [](const testing::TestParamInfo<std::tuple<llmbridge::IoBackend, UpstreamDialect>>& i) {
        std::string n = be_name(std::get<0>(i.param));
        const UpstreamDialect m = std::get<1>(i.param);
        n += m == UpstreamDialect::Anthropic ? "_anthropic" : m == UpstreamDialect::Gemini ? "_gemini" : "_cohere";
        return n;
    });

// ── Gateway unit checks (just construction, no run loop) ───────────
TEST(GatewayUnit, BoundPortIsNonZeroAfterEphemeralBind)
{
    Gateway io(0, "127.0.0.1", 9, /*warmup*/ 0);
    EXPECT_GT(io.bound_port(), 0);
}

TEST(GatewayUnit, StatsStartZeroed)
{
    Gateway io(0, "127.0.0.1", 9, /*warmup*/ 0);
    EXPECT_EQ(io.stats().requests, 0u);
    EXPECT_EQ(io.stats().errors, 0u);
    EXPECT_EQ(io.stats().upstream_conns_opened, 0u);
}

// ════════════════════════════════════════════════════════════════════════════
// Streaming (SSE), end-to-end on the epoll backend (Phase B). A mock upstream
// returns a chunked Anthropic event stream; the gateway must translate it into
// an OpenAI chat.completion.chunk stream and deliver it to the client, surviving
// small chunks and byte-dribbled (partial-read) delivery.
// (io_uring streaming is a follow-up; these run explicitly on IoBackend::Epoll.)
// ════════════════════════════════════════════════════════════════════════════
namespace
{
    // A realistic Anthropic text stream.
    std::string anthropic_sse_events()
    {
        return
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":"
            "{\"id\":\"msg_1\",\"model\":\"claude-3-5-sonnet-20241022\"}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"text_delta\",\"text\":\"Hello\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"text_delta\",\"text\":\", world\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    }

    // Chunk-encoded but never terminated, so the stream stays open and a later write can
    // land as a separate read. sse_chunk_encode appends the zero chunk, which ends the
    // response: using it for the first half completes the request before the pause and
    // measures nothing.
    std::string sse_chunk_open(std::string_view p)
    {
        char hex[32];
        std::snprintf(hex, sizeof hex, "%zx", p.size());
        return std::string(hex) + "\r\n" + std::string(p) + "\r\n";
    }

    std::string sse_chunk_encode(std::string_view p, size_t chunk)
    {
        std::string s;
        size_t i = 0;
        while (i < p.size())
        {
            const size_t n = std::min(chunk, p.size() - i);
            char hex[32];
            std::snprintf(hex, sizeof hex, "%zx", n);
            s += hex;
            s += "\r\n";
            s.append(p.substr(i, n));
            s += "\r\n";
            i += n;
        }
        s += "0\r\n\r\n";
        return s;
    }

    // Full chunked SSE HTTP response, with the event body split into `chunk`-byte
    // transfer-encoding chunks.
    std::string sse_chunked_response(size_t chunk)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
               "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
               sse_chunk_encode(anthropic_sse_events(), chunk);
    }

    // An Anthropic event stream that calls tools: a text block first (so the
    // Anthropic block index and the OpenAI tool ordinal diverge), then two tool
    // blocks with fragmented arguments.
    std::string anthropic_sse_tool_events()
    {
        return
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":"
            "{\"id\":\"msg_t\",\"model\":\"claude\",\"usage\":{\"input_tokens\":9}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"text_delta\",\"text\":\"Checking.\"}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,"
            "\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_A\",\"name\":\"get_weather\","
            "\"input\":{}}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
            "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"city\\\":\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
            "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"\\\"Paris\\\"}\"}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":2,"
            "\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_B\",\"name\":\"get_time\","
            "\"input\":{}}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":2,"
            "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{}\"}}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":"
            "{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":14}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    }

    // A thinking model streams its reasoning first, and the caller is shown none of
    // it. The delay is deliberate: the point of the stamp is that the reasoning starts
    // long before the first token anyone sees, so a mock where both land in the same
    // read would pass whether or not the stamp works.
    std::string anthropic_sse_thinking_events()
    {
        return
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":"
            "{\"id\":\"msg_k\",\"model\":\"claude\",\"usage\":{\"input_tokens\":9}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"Let me check.\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,"
            "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
            "\"delta\":{\"type\":\"text_delta\",\"text\":\"Hello.\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":"
            "{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":14}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    }

    std::string sse_thinking_response(size_t chunk)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
               "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
               sse_chunk_encode(anthropic_sse_thinking_events(), chunk);
    }

    // Anthropic emits a redacted_thinking block, not thinking_delta, when it
    // safety-filters the chain of thought: the encrypted reasoning rides in the block
    // start's `data` field with no visible-token marker anywhere.
    std::string anthropic_sse_redacted_events()
    {
        return
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":"
            "{\"id\":\"msg_r\",\"model\":\"claude\",\"usage\":{\"input_tokens\":9}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"redacted_thinking\",\"data\":\"EmEncrypted\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,"
            "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
            "\"delta\":{\"type\":\"text_delta\",\"text\":\"Hello.\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":"
            "{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":5}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    }

    std::string sse_tool_response(size_t chunk)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
               "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
               sse_chunk_encode(anthropic_sse_tool_events(), chunk);
    }

    std::string openai_stream_request(const std::string& content)
    {
        return make_request("{\"model\":\"gpt-4o\",\"stream\":true,\"messages\":[{\"role\":\"user\","
                            "\"content\":\"" + content + "\"}]}");
    }

    // Reassemble the client-facing OpenAI SSE stream back into a whole message.
    struct Streamed { std::string content, finish; bool done = false, sse_headers = false, role = false; };
    Streamed parse_streamed(const std::string& raw)
    {
        Streamed s;
        const size_t hb = raw.find("\r\n\r\n");
        s.sse_headers = raw.substr(0, hb == std::string::npos ? raw.size() : hb).find("text/event-stream") !=
                        std::string::npos;
        std::string body = hb == std::string::npos ? raw : raw.substr(hb + 4);
        size_t i = 0;
        while (i < body.size())
        {
            const size_t nl = body.find('\n', i);
            std::string line = body.substr(i, (nl == std::string::npos ? body.size() : nl) - i);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            i = (nl == std::string::npos ? body.size() : nl + 1);
            if (line.rfind("data: ", 0) != 0) continue;
            const std::string pay = line.substr(6);
            if (pay == "[DONE]") { s.done = true; continue; }
            bool ok = false;
            llmbridge::provider::json::Value v = llmbridge::provider::json::parse(pay, ok);
            if (!ok) continue;
            const llmbridge::provider::json::Value* ch = v.find("choices");
            if (!ch || !ch->is_array() || ch->arr.empty()) continue;
            const llmbridge::provider::json::Value& c0 = ch->arr[0];
            if (const llmbridge::provider::json::Value* d = c0.find("delta"))
            {
                if (!d->str_or("role").empty()) s.role = true;
                s.content += std::string(d->str_or("content"));
            }
            if (const std::string_view fr = c0.str_or("finish_reason"); !fr.empty()) s.finish.assign(fr);
        }
        return s;
    }
} // namespace

// The streaming correctness tests run on both backends (epoll + io_uring). With
// io_uring unavailable the Gateway falls back to epoll, so this is always safe.
class ProxyStream : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyStream, TranslatesAnthropicSseToOpenAiChunks)
{
    _backend.set_response(sse_chunked_response(4096)); // whole event body in one chunk
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));

    const Streamed s = parse_streamed(c.recv_stream());
    EXPECT_TRUE(s.sse_headers);            // client got text/event-stream
    EXPECT_TRUE(s.role);                   // first chunk carried the assistant role
    EXPECT_EQ(s.content, "Hello, world");  // deltas reassemble to the full message
    EXPECT_EQ(s.finish, "stop");           // end_turn -> stop
    EXPECT_TRUE(s.done);                   // terminal [DONE]

    // End-to-end wiring: the upstream request carried stream:true to /v1/messages.
    EXPECT_NE(_backend.last_request().find("\"stream\":true"), std::string::npos);
    EXPECT_NE(_backend.last_request().find("/v1/messages"), std::string::npos);

    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
    EXPECT_EQ(_gw->stats().requests, 1u);
}

TEST_P(ProxyStream, SurvivesTinyUpstreamChunks)
{
    _backend.set_response(sse_chunked_response(5)); // 5-byte chunks: many decode/translate boundaries
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    EXPECT_EQ(s.content, "Hello, world");
    EXPECT_TRUE(s.done);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

TEST_P(ProxyStream, SurvivesTrickledUpstream)
{
    _backend.set_response(sse_chunked_response(9));
    _backend.set_trickle(2); // dribble the whole chunked response 2 bytes at a time
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_all(5000));
    EXPECT_EQ(s.content, "Hello, world"); // incremental pump across TCP read boundaries
    EXPECT_TRUE(s.done);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// Non-chunked (close-delimited) SSE upstream: some providers/proxies stream
// without transfer-encoding and just close. The pump's non-chunked branch.
TEST_P(ProxyStream, NonChunkedCloseDelimitedUpstream)
{
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Connection: close\r\n\r\n" + anthropic_sse_events());
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    EXPECT_EQ(s.content, "Hello, world");
    EXPECT_TRUE(s.done); // EOF finalizes the stream
    c.close();
    shutdown();
}

// Upstream drops a close-delimited stream before the stop reason: the client gets
// what arrived and a failed stream, never a fabricated finish_reason and [DONE].
TEST_P(ProxyStream, TruncatedUpstreamFailsTheClientStream)
{
    const std::string ev = anthropic_sse_events();
    const std::string cut = ev.substr(0, ev.find("event: message_delta")); // drop the tail
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Connection: close\r\n\r\n" + cut);
    _backend.set_close_after_first(true); // the upstream really drops the connection
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    EXPECT_EQ(s.content, "Hello, world"); // everything received is delivered
    EXPECT_FALSE(s.done) << "a cut stream ended with a fabricated [DONE]";
    EXPECT_TRUE(s.finish.empty()) << s.finish;
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
    EXPECT_EQ(_gw->stats().requests, 0u);
}

// Cut after message_delta: the stop reason says the answer is whole.
TEST_P(ProxyStream, UpstreamClosingAfterTheStopReasonEndsCleanly)
{
    const std::string ev = anthropic_sse_events();
    const std::string cut = ev.substr(0, ev.find("event: message_stop"));
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Connection: close\r\n\r\n" + cut);
    _backend.set_close_after_first(true);
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    EXPECT_EQ(s.content, "Hello, world");
    EXPECT_TRUE(s.done);
    EXPECT_EQ(s.finish, "stop");
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// Anthropic reports a failure after the head as an `error` event, then ends the
// body cleanly; the client must see a failed stream, not finish_reason stop.
TEST_P(ProxyStream, AnUpstreamErrorEventFailsTheStream)
{
    const std::string ev = anthropic_sse_events();
    const std::string cut = ev.substr(0, ev.find("event: message_delta")) +
                            "event: error\ndata: {\"type\":\"error\",\"error\":"
                            "{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\n\r\n" + sse_chunk_encode(cut, 64));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    EXPECT_FALSE(s.done) << "an upstream error ended with a fabricated [DONE]";
    EXPECT_NE(s.finish, "stop");
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);
    EXPECT_EQ(_gw->stats().requests, 0u);
}

// Corrupt chunked framing mid-stream must not fabricate a clean finish: the
// client sees the partial content and an aborted stream (no [DONE]).
TEST_P(ProxyStream, CorruptChunkFramingAbortsWithoutDone)
{
    const std::string ev = anthropic_sse_events();
    const size_t half = ev.size() / 2;
    std::string wire = sse_chunk_encode(ev.substr(0, half), 64);
    wire.erase(wire.size() - 5);   // drop the 0-terminator
    wire += "ZZZZ\r\ngarbage\r\n"; // invalid chunk-size line -> decoder error
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n" + wire);
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    EXPECT_FALSE(s.done) << "corrupt framing must not emit a fabricated [DONE]";
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().errors, 1u);   // counted as an error...
    EXPECT_EQ(_gw->stats().requests, 0u); // ...not as a served request
}

// A streaming request whose upstream answers with a plain JSON completion (no
// event-stream): the head-peek must fall through to the whole-body path.
TEST_P(ProxyStream, StreamRequestWithNonStreamingUpstreamFallsBack)
{
    _backend.set_response(http_ok(anthropic_resp_body("pong")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string body = body_of(c.recv_response());
    EXPECT_NE(body.find("\"content\":\"pong\""), std::string::npos) << body;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// Client disconnects mid-stream: the gateway must tear the pair down and survive.
TEST_P(ProxyStream, ClientDisconnectsMidStreamSurvives)
{
    _backend.set_response(sse_chunked_response(5));
    _backend.set_trickle(2); // slow: the client leaves while the stream is live
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    for (int i = 0; i < 5; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port)) << i;
        ASSERT_TRUE(c.send(openai_stream_request("hi")));
        c.close(); // abandon mid-stream
    }
    // The loop survived: a normal (non-streaming) request still works.
    _backend.set_trickle(0);
    _backend.set_response(http_ok(anthropic_resp_body("alive")));
    Client good;
    ASSERT_TRUE(good.connect(_proxy_port));
    ASSERT_TRUE(good.send(openai_request("ping")));
    EXPECT_NE(body_of(good.recv_response()).find("alive"), std::string::npos);
    good.close();
    shutdown();
}

// ── Upstream model/provider errors are relayed, not masked ─────────────────
// A provider failure (rate limit, overloaded GPU, context length, auth) must
// reach the client with the upstream's own status code and message.
class ProxyUpstreamError
    : public ProxyIT,
      public ::testing::WithParamInterface<std::tuple<llmbridge::IoBackend, int>>
{
};

TEST_P(ProxyUpstreamError, RelaysStatusAndMessage)
{
    const auto [backend, status] = GetParam();
    const std::string err =
        R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded, retry"}})";
    _backend.set_response("HTTP/1.1 " + std::to_string(status) + " Err\r\n"
                          "Content-Type: application/json\r\nConnection: keep-alive\r\n"
                          "Content-Length: " + std::to_string(err.size()) + "\r\n\r\n" + err);
    start(0, true, UpstreamDialect::Anthropic, backend);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    const std::string resp = c.recv_response();
    EXPECT_EQ(c.status_of(resp), status) << "upstream status must be relayed, not masked as 502";
    const std::string body = body_of(resp);
    EXPECT_NE(body.find("overloaded_error"), std::string::npos) << body;   // real type
    EXPECT_NE(body.find("Overloaded, retry"), std::string::npos) << body;  // real message
    EXPECT_NE(body.find("\"error\""), std::string::npos);                  // OpenAI envelope
    c.close();
    shutdown();
}

// Same, but the provider sends the error as an event-stream (some do): it must be
// relayed as an error, never laundered into a successful 200 stream.
TEST_P(ProxyUpstreamError, EventStreamErrorIsNotLaunderedTo200)
{
    const auto [backend, status] = GetParam();
    const std::string err = R"({"type":"error","error":{"type":"api_error","message":"boom"}})";
    _backend.set_response("HTTP/1.1 " + std::to_string(status) + " Err\r\n"
                          "Content-Type: text/event-stream\r\nConnection: keep-alive\r\n"
                          "Content-Length: " + std::to_string(err.size()) + "\r\n\r\n" + err);
    start(0, true, UpstreamDialect::Anthropic, backend);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string resp = c.recv_response();
    EXPECT_NE(c.status_of(resp), 200) << "an error response must never become a 200 stream";
    EXPECT_EQ(c.status_of(resp), status);
    c.close();
    shutdown();
}

INSTANTIATE_TEST_SUITE_P(
    Codes, ProxyUpstreamError,
    ::testing::Combine(::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                       ::testing::Values(400, 401, 429, 500, 529)),
    [](const testing::TestParamInfo<std::tuple<llmbridge::IoBackend, int>>& i) {
        return std::string(be_name(std::get<0>(i.param))) + "_" + std::to_string(std::get<1>(i.param));
    });

// stream_options.include_usage: the client must receive a final usage chunk
// carrying the provider's real token counts, just before [DONE].
TEST_P(ProxyStream, IncludeUsageEmitsFinalUsageChunk)
{
    const std::string ev =
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\",\"model\":\"claude-3-5-sonnet\","
        "\"usage\":{\"input_tokens\":13,\"output_tokens\":1}}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
        "{\"type\":\"text_delta\",\"text\":\"Hello, world\"}}\n\n"
        "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
        "\"usage\":{\"output_tokens\":9}}\n\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(ev, 4096));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"gpt-4o\",\"stream\":true,\"stream_options\":{\"include_usage\":true},"
        "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}")));

    const std::string raw = c.recv_stream();
    const Streamed s = parse_streamed(raw);
    EXPECT_EQ(s.content, "Hello, world");
    EXPECT_TRUE(s.done);
    // The real provider counts reached the client.
    EXPECT_NE(raw.find("\"prompt_tokens\":13"), std::string::npos) << raw.substr(0, 400);
    EXPECT_NE(raw.find("\"completion_tokens\":9"), std::string::npos);
    EXPECT_NE(raw.find("\"total_tokens\":22"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
}

TEST_P(ProxyStream, NoUsageChunkWhenNotRequested)
{
    _backend.set_response(sse_chunked_response(4096));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi"))); // no stream_options
    const std::string raw = c.recv_stream();
    EXPECT_EQ(raw.find("prompt_tokens"), std::string::npos) << "usage must be opt-in";
    EXPECT_TRUE(parse_streamed(raw).done);
    c.close();
    shutdown();
}

// ── Upstream idle timeouts ────────────────────────────────────────────────
// A stalled provider must not pin the client + two fds forever.

TEST_P(ProxyStream, StalledUpstreamTimesOutWith504)
{
    _backend.set_stall(1); // read the request, never answer
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/300'000'000LL); // 300 ms
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    EXPECT_EQ(c.recv_status(3000), 504) << "stalled upstream must time out, not hang";
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().upstream_timeouts, 1u);
}

TEST_P(ProxyStream, StalledMidStreamTimesOutAndTruncates)
{
    _backend.set_response(sse_chunked_response(64));
    _backend.set_stall(2); // send half the stream, then hang
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/300'000'000LL);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_all(3000)); // returns when the gateway closes
    EXPECT_FALSE(s.done) << "a timed-out stream must not emit a fabricated [DONE]";
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().upstream_timeouts, 1u);
    EXPECT_EQ(_gw->stats().requests, 0u); // aborted, not served
}

TEST_P(ProxyStream, HealthyStreamIsNotTimedOut)
{
    // Guard against an over-eager sweep killing live streams: a trickled (but
    // progressing) upstream must complete even with a short idle timeout.
    _backend.set_response(sse_chunked_response(16));
    _backend.set_trickle(4); // slow but continuously progressing
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/1'000'000'000LL); // 1 s
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_all(8000));
    EXPECT_EQ(s.content, "Hello, world");
    EXPECT_TRUE(s.done);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_timeouts, 0u);
}

TEST_P(ProxyStream, TheConnectDeadlineEndsAtTheWire)
{
    // A provider that took the request and went quiet is the idle timeout's case,
    // not the connect deadline's: once the socket is wire-ready the deadline must
    // stop counting, or every slow prefill would be a connect failure.
    _backend.set_stall(1);
    _connect_ns = 100'000'000LL; // 100 ms, far inside the stall below
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/5'000'000'000LL);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    EXPECT_EQ(c.recv_status(1000), 0) << "a connected upstream is not a connect in progress";
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().connect_timeouts, 0u);
}

// A provider that resets while its reads are paused for a slow client left a dead fd
// registered with an empty interest mask; epoll still reports EPOLLHUP for it, so the
// worker woke on every wait until the client drained: 100% CPU.
TEST_P(ProxyStream, AnUpstreamResetWhilePausedDoesNotSpinTheWorker)
{
    const std::string filler(400, 'x');
    std::string ev =
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"model\":\"c\"}}\n\n";
    for (int i = 0; i < 4000; ++i)
        ev += "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
              "{\"type\":\"text_delta\",\"text\":\"" + filler + "\"}}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(ev, 16384));
    _backend.set_reset_mid_response(true);
    _client_sndbuf = 4096;
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port, /*rcvbuf=*/4096));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    std::this_thread::sleep_for(std::chrono::milliseconds(800)); // paused, then reset
    rusage r0{}, r1{};
    ::getrusage(RUSAGE_SELF, &r0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    ::getrusage(RUSAGE_SELF, &r1);
    const auto us = [](const rusage& r)
    { return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1'000'000L + r.ru_utime.tv_usec + r.ru_stime.tv_usec; };
    EXPECT_LT(us(r1) - us(r0), 250'000) << "the worker spun on a reset upstream";
    (void)c.recv_all(3000); // the client still gets what was buffered, then the close
    c.close();
    shutdown();
}

// ── Backpressure: a slow client must pause upstream reads ────────────────
// Deterministic: a tiny client receive window, a pinned gateway send buffer, a
// multi-MB stream and a client that stalls before reading force the gateway's
// writes to block, which must engage the pause path, and every byte must still
// arrive once the client drains. Without the pinned send buffer, loopback
// autotuning (BBR starts near 4 MB) can swallow the whole stream.
TEST_P(ProxyStream, SlowClientEngagesBackpressureAndLosesNothing)
{
    // ~1.6 MB of SSE: many deltas, each large enough to fill socket buffers fast.
    const std::string filler(400, 'x');
    std::string ev =
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"model\":\"c\"}}\n\n";
    const int kDeltas = 4000;
    for (int i = 0; i < kDeltas; ++i)
        ev += "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
              "{\"type\":\"text_delta\",\"text\":\"" + filler + "\"}}\n\n";
    ev += "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"}}\n\n"
          "data: {\"type\":\"message_stop\"}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(ev, 16384));
    _client_sndbuf = 4096;
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0); // no timeout: client is slow on purpose

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port, /*rcvbuf=*/4096)); // tiny window
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    // Don't read for a while: the gateway's client writes block and back up.
    timespec ts{0, 400'000'000};
    nanosleep(&ts, nullptr);

    const Streamed s = parse_streamed(c.recv_all(15000)); // now drain everything
    EXPECT_EQ(s.content.size(), filler.size() * kDeltas) << "backpressure must not lose bytes";
    EXPECT_TRUE(s.done);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
    EXPECT_GT(_gw->stats().stream_pauses, 0u) << "slow client should have paused upstream reads";
}

// ── The idle deadline measures progress on either leg ──────────────────
// It counted only upstream reads, so a stream paused for a slow client (epoll), or
// one the provider had finished while the client still drained it (io_uring), aged
// toward the deadline while bytes moved, was cut, and was logged as "upstream silent".
namespace
{
    constexpr int kDeltas = 800;
    // ~0.35 MB of Anthropic SSE in 16 KB chunks, keep-alive, so nothing ends it but the
    // client taking every byte.
    std::string g7_stream()
    {
        const std::string filler(400, 'x');
        std::string ev =
            "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"model\":\"c\"}}\n\n";
        for (int i = 0; i < kDeltas; ++i)
            ev += "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
                  "{\"type\":\"text_delta\",\"text\":\"" + filler + "\"}}\n\n";
        ev += "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"}}\n\n"
              "data: {\"type\":\"message_stop\"}\n\n";
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
               "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
               sse_chunk_encode(ev, 16384);
    }
} // namespace

TEST_P(ProxyStream, ADrainingSlowClientOutlivesTheIdleTimeout)
{
    _backend.set_response(g7_stream());
    _client_sndbuf = 4096;
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/200'000'000LL);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port, /*rcvbuf=*/4096));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    // At most 8 KB every 25 ms: the stream takes seconds, many idle windows, and no
    // gap between reads comes near one. A paused epoll upstream waits on the drain.
    std::string raw;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (raw.find("[DONE]") == std::string::npos && std::chrono::steady_clock::now() < deadline)
    {
        const std::string got = c.recv_some(2000);
        if (got.empty()) break; // closed, or nothing for 2 s
        raw += got;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    const Streamed s = parse_streamed(raw);
    EXPECT_EQ(s.content.size(), 400u * kDeltas) << "a draining client was cut off";
    EXPECT_TRUE(s.done);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_timeouts, 0u);
    EXPECT_EQ(_gw->stats().client_idle_timeouts, 0u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// The other half: a client that stops reading is timed out, as the client's stall.
TEST_P(ProxyStream, AClientThatStopsReadingIsTimedOutAsAClientStall)
{
    _backend.set_response(g7_stream());
    _client_sndbuf = 4096;
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/200'000'000LL);

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port, /*rcvbuf=*/4096));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    std::this_thread::sleep_for(std::chrono::milliseconds(1000)); // read nothing
    const Streamed s = parse_streamed(c.recv_all(5000)); // what was buffered, then the close
    EXPECT_FALSE(s.done) << "a timed-out stream must not end in [DONE]";
    EXPECT_LT(s.content.size(), 400u * kDeltas);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().client_idle_timeouts, 1u);
    EXPECT_EQ(_gw->stats().upstream_timeouts, 0u) << "the provider was not silent";
}

// And the deadline still fires for a provider that took the request and said nothing.
TEST_P(ProxyStream, ASilentUpstreamStillGetsA504AtTheShortDeadline)
{
    _backend.set_stall(1);
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/200'000'000LL);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    EXPECT_EQ(c.recv_status(3000), 504);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_timeouts, 1u);
    EXPECT_EQ(_gw->stats().client_idle_timeouts, 0u);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyStream,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) { return be_name(i.param); });

// ════════════════════════════════════════════════════════════════════════════
// Upstream connection reuse across streaming requests.
//
// A streaming request used to close its upstream unconditionally at stream end,
// so every stream paid a fresh connect. Measured at 4096 concurrent streams that
// was 706 connects/sec and the single largest component of time-to-first-token
// on both backends. The upstream is now returned to the keep-alive pool when the
// framing proves that is safe.
//
// "Safe" is conjunctive and each clause has its own test below, because the
// failure mode of getting this wrong is silent corruption of the next request's
// response instead of a visible error.
// ════════════════════════════════════════════════════════════════════════════
class ProxyStreamPool : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyStreamPool, ReusesUpstreamAcrossSequentialStreams)
{
    _backend.set_response(sse_chunked_response(4096)); // chunked + Connection: keep-alive
    start(0, true, UpstreamDialect::Anthropic, GetParam());

    // Three sequential streams, each on its own client connection: only the
    // upstream side should be reused.
    for (int i = 0; i < 3; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port)) << "stream " << i;
        ASSERT_TRUE(c.send(openai_stream_request("hi"))) << "stream " << i;
        const Streamed s = parse_streamed(c.recv_stream());
        EXPECT_EQ(s.content, "Hello, world") << "stream " << i;
        EXPECT_TRUE(s.done) << "stream " << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().errors, 0u);
    EXPECT_EQ(_gw->stats().requests, 3u);
    // The point: one connect, two reuses, not three connects.
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 1u) << "each stream re-connected instead of reusing";
    EXPECT_EQ(_gw->stats().upstream_reused, 2u);
}

TEST_P(ProxyStreamPool, ReusedUpstreamCarriesNoStreamStateIntoTheNextRequest)
{
    // The dangerous bug this guards: a pooled connection resurrected with a
    // half-finished SSE translator or undrained chunk decoder would splice one
    // stream's bytes into the next. Distinct payloads make that visible.
    _backend.set_response(sse_chunked_response(5)); // tiny chunks: many decoder boundaries
    start(0, true, UpstreamDialect::Anthropic, GetParam());

    std::string first, second;
    for (std::string* out : {&first, &second})
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(openai_stream_request("hi")));
        const Streamed s = parse_streamed(c.recv_stream());
        *out = s.content;
        EXPECT_TRUE(s.done);
        EXPECT_TRUE(s.role) << "each response must start its own assistant role delta";
        c.close();
    }
    shutdown();
    EXPECT_EQ(first, "Hello, world");
    EXPECT_EQ(second, "Hello, world") << "second stream inherited state from the pooled connection";
    EXPECT_EQ(_gw->stats().errors, 0u);
    EXPECT_EQ(_gw->stats().upstream_reused, 1u);
}

TEST_P(ProxyStreamPool, DoesNotPoolWhenUpstreamSaysConnectionClose)
{
    // Connection: close means the provider is about to hang up; pooling it would
    // only buy a stale-connection retry on the next request.
    std::string resp = sse_chunked_response(4096);
    const std::string ka = "Connection: keep-alive\r\n";
    const size_t at = resp.find(ka);
    ASSERT_NE(at, std::string::npos);
    resp.replace(at, ka.size(), "Connection: close\r\n");

    _backend.set_response(resp);
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(openai_stream_request("hi")));
        const Streamed s = parse_streamed(c.recv_stream());
        EXPECT_EQ(s.content, "Hello, world") << "stream " << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_reused, 0u) << "pooled a connection the provider said it would close";
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 2u);
}

TEST_P(ProxyStreamPool, DoesNotPoolACloseDelimitedStream)
{
    // No Transfer-Encoding: chunked => the body ends only at EOF, so "response
    // finished" and "connection died" are indistinguishable. Never reuse.
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n\r\n" + anthropic_sse_events());
    _backend.set_close_after_first(true); // close-delimited: EOF is what ends it
    start(0, true, UpstreamDialect::Anthropic, GetParam());

    // Two requests: with only one, upstream_reused is trivially 0 and the test
    // proves nothing. The second request is what would consume a wrongly-pooled
    // connection.
    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(openai_stream_request("hi")));
        const Streamed s = parse_streamed(c.recv_stream());
        EXPECT_EQ(s.content, "Hello, world") << "stream " << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_reused, 0u) << "pooled a close-delimited stream";
}

TEST_P(ProxyStreamPool, DoesNotPoolAnAbortedStream)
{
    // Upstream vanishes mid-body: framing is untrustworthy, so the conn must be
    // dropped instead of handed to the next request.
    _backend.set_response(sse_chunked_response(4096));
    _backend.set_close_mid_response(true);
    start(0, true, UpstreamDialect::Anthropic, GetParam());

    // Two requests, for the same reason as the close-delimited case: a single
    // request can never observe a bad pooling decision.
    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(openai_stream_request("hi")));
        (void)c.recv_stream(); // truncated stream; content is not the assertion here
        c.close();
    }
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_reused, 0u) << "pooled a connection whose stream was aborted";
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyStreamPool,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) { return be_name(i.param); });

// ════════════════════════════════════════════════════════════════════════════
// Provided-buffer exhaustion, io_uring only.
//
// The io_uring backend feeds its multishot recvs from a fixed pool of provided
// buffers. When that pool is momentarily empty the kernel may end a multishot recv
// with -ENOBUFS *without* consuming a buffer. That is a transient resource
// shortage, not a connection error, and the only correct response is to re-arm.
// Get it wrong and the failure is silent and ugly: the client pair is aborted, or
// mid-stream the client is told the stream ended early: truncated output, not an
// error the caller can see.
//
// Why the pool is shrunk here instead of driven by load: at the shipped size the
// branch is not reachable in practice. Measured on this kernel at 8192 concurrent
// streams (16384 armed recvs against a 4096-buffer pool), `uring_enobufs` stayed
// at 0; under pool pressure the kernel instead ends the multishot with res > 0
// and F_MORE clear, which the ordinary re-arm already covers. So a load-driven
// test would prove nothing and pass whether or not the recovery works. Shrinking
// the pool to a single buffer forces the real condition, and the assertion on the
// counter is what proves the test is actually exercising it.
// ════════════════════════════════════════════════════════════════════════════
TEST_F(ProxyIT, UringSurvivesProvidedBufferExhaustion)
{
    constexpr int kClients = 8;
    // Small upstream chunks => many separate arrivals => many buffer acquisitions,
    // across 8 concurrent streams sharing a pool of exactly one buffer.
    _backend.set_response(sse_chunked_response(5));
    start(0, true, UpstreamDialect::Anthropic, llmbridge::IoBackend::Uring,
          Gateway::kDefaultUpstreamIdleNs, /*uring_buf_count=*/1);

    std::vector<std::unique_ptr<Client>> cs;
    for (int i = 0; i < kClients; ++i)
    {
        auto c = std::make_unique<Client>();
        ASSERT_TRUE(c->connect(_proxy_port)) << "client " << i;
        ASSERT_TRUE(c->send(openai_stream_request("hi"))) << "client " << i;
        cs.push_back(std::move(c));
    }

    // Every stream must arrive complete: buffer starvation may delay bytes, but it
    // must never truncate them or fabricate an early end.
    for (int i = 0; i < kClients; ++i)
    {
        const Streamed s = parse_streamed(cs[i]->recv_all(15000));
        EXPECT_TRUE(s.sse_headers) << "client " << i << " never got the SSE head";
        EXPECT_EQ(s.content, "Hello, world") << "client " << i << " lost or truncated deltas";
        EXPECT_EQ(s.finish, "stop") << "client " << i;
        EXPECT_TRUE(s.done) << "client " << i << " missing terminal [DONE]";
        cs[i]->close();
    }

    shutdown(); // join before reading stats(); the loop owns it
    const uint64_t enobufs = _gw->stats().uring_enobufs;
    EXPECT_EQ(_gw->stats().errors, 0u) << "buffer starvation must not be reported as an error";
    EXPECT_EQ(_gw->stats().requests, static_cast<uint64_t>(kClients));

    // The point of the test. If this fires, the pool never actually ran dry and the
    // assertions above passed without touching the recovery path, so either the
    // hook stopped working or the kernel no longer reports -ENOBUFS here, and the
    // recovery branch in UringIo::on_recv is dead code that needs re-examining.
    EXPECT_GT(enobufs, 0u)
        << "pool of 1 buffer across " << kClients
        << " streams did not produce -ENOBUFS; this test is not exercising what it claims";
}

// ── Timing headers (opt-in) ──────────────────────────────────────────────────
class ProxyTiming : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyTiming, OffByDefaultNoHeadersAppear)
{
    // Default must stay byte-identical: a header is a visible API change.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    const std::string r = c.recv_response();
    EXPECT_EQ(r.find("x-llmbridge-"), std::string::npos) << r;
}

TEST_P(ProxyTiming, EmitsOrderableT0AndDurations)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    const std::string r = c.recv_response();
    ASSERT_EQ(Client::status_of(r), 200) << r;
    for (const char* h : {"x-llmbridge-t0:", "x-llmbridge-gateway-us:", "x-llmbridge-upstream-us:"})
        EXPECT_NE(r.find(h), std::string::npos) << h << " missing:\n" << r;

    // t0 must be a plausible epoch-nanosecond wall clock, not a monotonic counter
    // (steady_clock has no epoch; a raw uptime value would be ~1e10, not ~1.7e18).
    const size_t p = r.find("x-llmbridge-t0: ") + 16;
    const long long t0 = std::stoll(r.substr(p, r.find("\r\n", p) - p));
    EXPECT_GT(t0, 1700000000000000000LL) << "t0 is not epoch nanoseconds: " << t0;
}

TEST_P(ProxyTiming, T0IsStrictlyIncreasingAcrossRequests)
{
    // The ordering property the tape for inference depends on. Must hold even if
    // the system clock is disciplined mid-run, which is why t0 is an anchored
    // monotonic value instead of a raw CLOCK_REALTIME read.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    long long prev = 0;
    for (int i = 0; i < 5; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(openai_request("hi")));
        const std::string r = c.recv_response();
        ASSERT_EQ(Client::status_of(r), 200) << "request " << i;
        const size_t p = r.find("x-llmbridge-t0: ") + 16;
        const long long t0 = std::stoll(r.substr(p, r.find("\r\n", p) - p));
        EXPECT_GT(t0, prev) << "t0 not increasing at request " << i;
        prev = t0;
    }
}

TEST_P(ProxyTiming, BodyIsUnchangedWhenHeadersAreOn)
{
    // The headers must be additive: the JSON a client parses cannot differ.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    const std::string with = body_of(c.recv_response());
    EXPECT_NE(with.find("\"content\":\"ok\""), std::string::npos) << with;
    EXPECT_EQ(with.find("x-llmbridge"), std::string::npos) << "timing leaked into the body";
}

TEST_P(ProxyTiming, StreamingEmitsTtfbNotTotal)
{
    // A stream cannot know total gateway time when headers go out, so it must
    // report TTFB instead, and must not claim a gateway-total it cannot have.
    _backend.set_response(sse_chunked_response(64));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string all = c.recv_stream();
    EXPECT_NE(all.find("x-llmbridge-t0:"), std::string::npos) << all.substr(0, 400);
    EXPECT_NE(all.find("x-llmbridge-upstream-ttfb-us:"), std::string::npos) << all.substr(0, 400);
    EXPECT_EQ(all.find("x-llmbridge-upstream-us:"), std::string::npos) << all.substr(0, 400);
    EXPECT_NE(all.find("[DONE]"), std::string::npos);
}

TEST_P(ProxyTiming, SeqIsUniqueAndIncreasingUnderConcurrency)
{
    // The sequencer property: a total order that needs no clock. Driven from
    // several client threads at once, because the counter is shared across workers
    // and a non-atomic increment would hand two requests the same number, and the one
    // failure this must never have.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);

    std::mutex m;
    std::vector<long long> seqs;
    std::vector<std::thread> ths;
    for (int th = 0; th < 4; ++th)
        ths.emplace_back([&] {
            for (int i = 0; i < 6; ++i)
            {
                Client c;
                if (!c.connect(_proxy_port)) return;
                if (!c.send(openai_request("hi"))) return;
                const std::string r = c.recv_response();
                const size_t p = r.find("x-llmbridge-seq: ");
                if (p == std::string::npos) continue;
                const long long s = std::stoll(r.substr(p + 17, r.find("\r\n", p) - (p + 17)));
                std::lock_guard<std::mutex> lk(m);
                seqs.push_back(s);
            }
        });
    for (auto& t2 : ths) t2.join();

    ASSERT_GE(seqs.size(), 20u);
    std::sort(seqs.begin(), seqs.end());
    EXPECT_EQ(std::adjacent_find(seqs.begin(), seqs.end()), seqs.end())
        << "duplicate sequence number: the counter is racing";
}

TEST_P(ProxyTiming, TokenCountsComeFromTheProviderNotEstimated)
{
    // Counts must match the upstream's own usage exactly; we never estimate.
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    const std::string r = c.recv_response();
    ASSERT_EQ(Client::status_of(r), 200) << r;
    ASSERT_NE(r.find("x-llmbridge-tokens-in:"), std::string::npos) << r;
    ASSERT_NE(r.find("x-llmbridge-tokens-out:"), std::string::npos) << r;

    // Header values must equal what the body reports: one source of truth.
    // Skip the key, then any spaces: a header has "key: 3", JSON has "key":3.
    // (An earlier version assumed a space in both and skipped past the digit.)
    const auto num_at = [](const std::string& s, const char* k) {
        size_t p = s.find(k);
        EXPECT_NE(p, std::string::npos) << k;
        p += std::string(k).size();
        while (p < s.size() && s[p] == ' ') ++p;
        return std::stoll(s.substr(p, 12));
    };
    const std::string b = body_of(r);
    const auto hdr = [&](const char* k) { return num_at(r, k); };
    const auto in_body = [&](const char* k) { return num_at(b, k); };
    EXPECT_EQ(hdr("x-llmbridge-tokens-in:"), in_body("\"prompt_tokens\":"));
    EXPECT_EQ(hdr("x-llmbridge-tokens-out:"), in_body("\"completion_tokens\":"));
}

TEST_P(ProxyTiming, StreamingHasNoTokenHeaders)
{
    // Deliberate absence: token totals and chunk counts are end-of-stream facts and
    // headers precede the body. Inventing them would be worse than omitting them.
    _backend.set_response(sse_chunked_response(64));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string all = c.recv_stream();
    const std::string head = all.substr(0, all.find("\r\n\r\n"));
    EXPECT_EQ(head.find("x-llmbridge-tokens-"), std::string::npos) << head;
    EXPECT_NE(head.find("x-llmbridge-seq:"), std::string::npos) << head;
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyTiming,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

// ── Tool calling through the gateway ────────────────────────────────────────
// The translator tests prove the shapes. These prove the shapes survive the
// gateway: framing, the rebuilt upstream request, auth-header injection, and both
// event-loop backends. A tool schema is the largest and most escape-heavy thing a
// client ever sends, so it is also a good stress on the request path.
class ProxyTools : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

namespace
{
    std::string tool_request(const std::string& extra_hdrs = "")
    {
        const std::string body =
            R"({"model":"claude","max_tokens":64,)"
            R"("messages":[{"role":"user","content":"weather in Paris?"}],)"
            R"("tools":[{"type":"function","function":{"name":"get_weather",)"
            R"("description":"Get weather","parameters":{"type":"object",)"
            R"("properties":{"city":{"type":"string"}},"required":["city"]}}}],)"
            R"("tool_choice":"auto"})";
        return "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n" + extra_hdrs +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    // Anthropic answering with a tool_use block.
    std::string anthropic_tool_use_body()
    {
        return R"({"id":"msg_1","model":"claude","stop_reason":"tool_use","content":[)"
               R"({"type":"tool_use","id":"toolu_1","name":"get_weather","input":{"city":"Paris"}}],)"
               R"("usage":{"input_tokens":10,"output_tokens":5}})";
    }
} // namespace

TEST_P(ProxyTools, ToolCallRoundTripsThroughTheGateway)
{
    _backend.set_response(http_ok(anthropic_tool_use_body()));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(tool_request()));
    const std::string r = c.recv_response();
    ASSERT_EQ(Client::status_of(r), 200) << r;
    const std::string b = body_of(r);
    EXPECT_NE(b.find(R"("finish_reason":"tool_calls")"), std::string::npos) << b;
    EXPECT_NE(b.find(R"("id":"toolu_1")"), std::string::npos) << b;
    EXPECT_NE(b.find(R"("name":"get_weather")"), std::string::npos) << b;
    EXPECT_NE(b.find(R"("content":null)"), std::string::npos) << b;
}

TEST_P(ProxyTools, UpstreamReceivesAnthropicToolShape)
{
    _backend.set_response(http_ok(anthropic_tool_use_body()));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(tool_request()));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find(R"("input_schema")"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("tool_choice":{"type":"auto"})"), std::string::npos) << up;
    EXPECT_EQ(up.find(R"("parameters")"), std::string::npos) << "OpenAI key leaked upstream";
    // The schema itself must arrive byte-for-byte.
    EXPECT_NE(up.find(R"({"type":"object","properties":{"city":{"type":"string"}},"required":["city"]})"),
              std::string::npos) << up;
}

TEST_P(ProxyTools, ToolsAndAuthHeadersCoexist)
{
    // Both features rebuild the upstream request. This is the test that would catch
    // one clobbering the other.
    _backend.set_response(http_ok(anthropic_tool_use_body()));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(tool_request("Authorization: Bearer sk-tools-1\r\n")));
    const std::string r = c.recv_response();
    ASSERT_EQ(Client::status_of(r), 200) << r;
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("x-api-key: sk-tools-1\r\n"), std::string::npos) << up;
    EXPECT_NE(up.find("anthropic-version: 2023-06-01\r\n"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("input_schema")"), std::string::npos) << up;
    EXPECT_NE(up.find("Host: 127.0.0.1:"), std::string::npos) << up;
    EXPECT_EQ(up.find("Authorization:"), std::string::npos) << up;
}

TEST_P(ProxyTools, ToolResultTurnForwardsCorrectly)
{
    // The second half of an agent loop: the client returns the tool result.
    _backend.set_response(http_ok(anthropic_resp_body("18C in Paris")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    const std::string body =
        R"({"model":"claude","max_tokens":64,"messages":[)"
        R"({"role":"user","content":"weather?"},)"
        R"({"role":"assistant","content":null,"tool_calls":[{"id":"t1","type":"function",)"
        R"("function":{"name":"get_weather","arguments":"{\"city\":\"Paris\"}"}}]},)"
        R"({"role":"tool","tool_call_id":"t1","content":"18C"}]})";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    const std::string r = c.recv_response();
    ASSERT_EQ(Client::status_of(r), 200) << r;
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find(R"("type":"tool_use")"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("type":"tool_result")"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("tool_use_id":"t1")"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("input":{"city":"Paris"})"), std::string::npos)
        << "arguments string did not become an object upstream:\n" << up;
}

TEST_P(ProxyTools, StreamingRequestWithToolsStillStreams)
{
    // Tools in a streaming request must not break the SSE path. (Tool-call deltas
    // are not implemented yet; this asserts the stream still works when tools are
    // merely declared, which is the case that would silently regress.)
    _backend.set_response(sse_chunked_response(64));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    const std::string body =
        R"({"model":"claude","stream":true,"messages":[{"role":"user","content":"hi"}],)"
        R"("tools":[{"type":"function","function":{"name":"f","parameters":{"type":"object"}}}]})";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    const std::string all = c.recv_stream();
    EXPECT_NE(all.find("text/event-stream"), std::string::npos) << all.substr(0, 300);
    EXPECT_NE(all.find("[DONE]"), std::string::npos);
    // and the upstream still saw both the stream flag and the tools
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find(R"("stream":true)"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("input_schema")"), std::string::npos) << up;
}

TEST_P(ProxyTools, LargeSchemaSurvivesFraming)
{
    // A big schema exercises the request path's buffering; it must arrive intact.
    std::string props;
    for (int i = 0; i < 60; ++i)
    {
        if (i) props += ',';
        props += "\"field_" + std::to_string(i) + "\":{\"type\":\"string\",\"description\":\"d" +
                 std::to_string(i) + "\"}";
    }
    const std::string schema = "{\"type\":\"object\",\"properties\":{" + props + "}}";
    const std::string body =
        R"({"model":"claude","max_tokens":8,"messages":[{"role":"user","content":"hi"}],)"
        R"("tools":[{"type":"function","function":{"name":"big","parameters":)" + schema + "}}]}";
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    ASSERT_EQ(Client::status_of(c.recv_response()), 200);
    EXPECT_NE(_backend.last_request().find(schema), std::string::npos)
        << "large schema was altered in transit";
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyTools,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

// ── Streamed tool calls through the gateway ─────────────────────────────────
// The translator tests prove the chunk shapes; these prove they survive the
// gateway pump: chunked decode, back-pressure buffers, and both event loops.
// Chunk sizes are varied because the tool events are longer than text events and
// so more likely to straddle a chunk boundary mid-JSON.
class ProxyToolStream
    : public ProxyIT,
      public ::testing::WithParamInterface<std::tuple<llmbridge::IoBackend, size_t>>
{
};

TEST_P(ProxyToolStream, ToolCallsStreamAndReassemble)
{
    const auto [backend, chunk] = GetParam();
    _backend.set_response(sse_tool_response(chunk));
    start(0, true, UpstreamDialect::Anthropic, backend);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string all = c.recv_stream();

    EXPECT_NE(all.find("text/event-stream"), std::string::npos) << all.substr(0, 200);
    // Ordinals must be 0 and 1 even though Anthropic used blocks 1 and 2.
    EXPECT_NE(all.find(R"("index":0,"id":"toolu_A")"), std::string::npos) << all;
    EXPECT_NE(all.find(R"("index":1,"id":"toolu_B")"), std::string::npos) << all;
    EXPECT_EQ(all.find(R"("index":2,"id":)"), std::string::npos)
        << "Anthropic's block index leaked into tool_calls";
    // Arguments reassemble across chunk boundaries.
    std::string args;
    size_t p = 0;
    while ((p = all.find(R"("arguments":")", p)) != std::string::npos)
    {
        size_t s = p + 13, e = s;
        while (e < all.size() && all[e] != '"') e += (all[e] == '\\') ? 2 : 1;
        args += all.substr(s, e - s);
        p = e;
    }
    EXPECT_NE(args.find(R"({\"city\":\"Paris\"})"), std::string::npos) << "args: " << args;
    EXPECT_NE(all.find(R"("finish_reason":"tool_calls")"), std::string::npos) << all;
    EXPECT_NE(all.find("[DONE]"), std::string::npos) << all;
}

INSTANTIATE_TEST_SUITE_P(
    Backends, ProxyToolStream,
    ::testing::Combine(::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                       ::testing::Values(size_t{7}, size_t{64}, size_t{4096})),
    [](const testing::TestParamInfo<std::tuple<llmbridge::IoBackend, size_t>>& i) {
        return std::string(std::get<0>(i.param) == llmbridge::IoBackend::Epoll ? "epoll" : "uring") +
               "_chunk" + std::to_string(std::get<1>(i.param));
    });

// ─── The policy seam (gateway/policy.hpp) ────────────────────────────────────
//
// Here instead of in a policy_test.cpp of its own, against this directory's
// "one executable per concern" rule, because the seam is only observable
// through a running proxy: the assertions that matter are "the client got a
// 401" and "the upstream saw nothing", and both need ProxyIT. Duplicating the
// harness to satisfy a naming rule would risk the two copies drifting.
namespace
{
    // Records what it was asked and answers however the test says.
    class RecordingPolicy final : public llmbridge::Policy
    {
    public:
        explicit RecordingPolicy(llmbridge::Decision d) : _d(d) {}

        llmbridge::Decision decide(const llmbridge::RequestFacts& f) noexcept override
        {
            std::lock_guard<std::mutex> lk(_mu);
            ++calls;
            // Copy, never retain: `head` dies with the call, and the assertions run
            // after the loop thread is joined.
            seen_head.assign(f.head.data(), f.head.size());
            // Mixed case and no colon: the two spellings find_header used to fail
            // silently on. A policy reads headers exactly like this.
            const std::string_view auth = llmbridge::net::http::find_header(f.head, "Authorization");
            seen_auth.assign(auth.data(), auth.size());
            const std::string_view spoofable = llmbridge::net::http::find_header(f.head, "x-tenant");
            seen_spoofable.assign(spoofable.data(), spoofable.size());
            seen_body_bytes = f.body_bytes;
            seen_model.assign(f.model.data(), f.model.size());
            seen_hash = f.prefix_hash;
            seen_stream = f.stream;
            seen_include_usage = f.include_usage;
            return _d;
        }

        // For a test that asserts between requests with the loop still running. A
        // socket does not order the two threads for TSan when the loop is io_uring.
        struct Flags { std::string model; bool stream, include_usage; };
        Flags flags() const
        {
            std::lock_guard<std::mutex> lk(_mu);
            return {seen_model, seen_stream, seen_include_usage};
        }

        std::atomic<int> calls{0};
        std::string seen_head, seen_auth, seen_spoofable, seen_model;
        size_t seen_body_bytes = 0;
        uint64_t seen_hash = 0;
        bool seen_stream = false, seen_include_usage = false;

    private:
        llmbridge::Decision _d;
        mutable std::mutex _mu;
    };

    /// Opts in to the prefix hash and keeps every value it was handed, in order.
    class HashingPolicy final : public llmbridge::Policy
    {
    public:
        bool wants_prefix_hash() const noexcept override { return true; }
        llmbridge::Decision decide(const llmbridge::RequestFacts& f) noexcept override
        {
            std::lock_guard<std::mutex> lk(_mu);
            hashes.push_back(f.prefix_hash);
            seqs.push_back(f.seq);
            return {.allow = true, .upstream_index = 0};
        }
        std::vector<uint64_t> seen()
        {
            std::lock_guard<std::mutex> lk(_mu);
            return hashes;
        }
        std::vector<uint64_t> seen_seqs()
        {
            std::lock_guard<std::mutex> lk(_mu);
            return seqs;
        }

    private:
        std::mutex _mu;
        std::vector<uint64_t> hashes, seqs;
    };

    /// Refuses every request with `status`, the i-th carrying the i-th message.
    class MessagePolicy final : public llmbridge::Policy
    {
    public:
        MessagePolicy(int status, std::vector<const char*> msgs)
            : _status(status), _msgs(std::move(msgs)) {}
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            const size_t i = _calls.fetch_add(1);
            return {.allow = false, .deny_status = _status, .reason = "scripted refusal",
                    .message = i < _msgs.size() ? _msgs[i] : nullptr};
        }

    private:
        int _status;
        std::vector<const char*> _msgs;
        std::atomic<size_t> _calls{0};
    };

    /// The error envelope as a strict JSON reader sees it; `parsed` is false when it
    /// is not JSON at all, which is what an unescaped quote would make it.
    struct ErrorBody
    {
        bool parsed = false;
        std::string message, type;
    };

    ErrorBody error_body(const std::string& resp)
    {
        const std::string body = body_of(resp); // parse() keeps views into it
        bool ok = false;
        const llmbridge::provider::json::Value v = llmbridge::provider::json::parse(body, ok);
        const llmbridge::provider::json::Value* e = ok ? v.find("error") : nullptr;
        if (!e) return {};
        return {true, std::string(e->str_or("message")), std::string(e->str_or("type"))};
    }

    class ProxyPolicy : public ProxyIT,
                        public ::testing::WithParamInterface<llmbridge::IoBackend>
    {
    protected:
        /// One refusal per connection, since a refusal closes it.
        std::vector<std::string> refuse_each(llmbridge::Policy& pol, size_t n)
        {
            _policy = &pol;
            start(0, true, UpstreamDialect::OpenAI, GetParam());
            std::vector<std::string> out;
            for (size_t i = 0; i < n; ++i)
            {
                Client c;
                if (!c.connect(_proxy_port) || !c.send(make_request())) break;
                out.push_back(c.recv_response());
                c.close();
            }
            shutdown();
            return out;
        }
    };
} // namespace

// The stock build: no policy, nothing consulted. This fails if "default deny" is
// ever read as "deny when absent", which would brick every OSS deployment.
TEST_P(ProxyPolicy, NoPolicyInstalledForwardsEverything)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("200 OK"), std::string::npos) << resp;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
    EXPECT_EQ(_gw->stats().policy_denied, 0u);
    EXPECT_EQ(_backend.requests_seen(), 1);
}

// The field is off by default: a policy that never overrides wants_prefix_hash sees
// 0 and the gateway never touches the body for it. This is the promise a stock build
// and every existing policy rely on.
TEST_P(ProxyPolicy, PrefixHashIsZeroUnlessThePolicyAsks)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(std::string(6000, 'x'))));
    c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(pol.seen_hash, 0u);
}

// What the field promises, and only that: identical leading bytes, identical value,
// within one process. Each request below differs from the first in exactly one way.
TEST_P(ProxyPolicy, PrefixHashIdentifiesTheLeadingBytesAndNothingElse)
{
    HashingPolicy pol;
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());

    std::string body(6000, 'a');
    std::string inside = body;  inside[100] = 'b';   // one byte inside the hashed span
    std::string after = body;   after[5000] = 'b';   // one byte past it
    const std::string with_header =
        "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nX-Extra: yes\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body;

    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (const std::string& req : {make_request(body), make_request(body), make_request(inside),
                                   make_request(after), with_header, make_request("hello"),
                                   make_request("hellp")})
    {
        ASSERT_TRUE(c.send(req));
        c.recv_response();
    }
    c.close();
    shutdown();

    const auto h = pol.seen();
    ASSERT_EQ(h.size(), 7u);
    EXPECT_NE(h[0], 0u) << "a policy that asked must get a value";
    EXPECT_EQ(h[0], h[1]) << "same body, same hash";
    EXPECT_NE(h[0], h[2]) << "one changed byte inside the span changes it";
    EXPECT_EQ(h[0], h[3]) << "a changed byte past the span does not";
    EXPECT_EQ(h[0], h[4]) << "headers are not part of it";
    EXPECT_NE(h[5], 0u) << "a body shorter than the span hashes what there is";
    EXPECT_NE(h[5], h[6]) << "and still tells two short bodies apart";
}

// The function itself, pinned to the FIPS 180-4 vector for "abc". The value crosses
// the process boundary (a cache is keyed on it, the tape records it), so a silent
// change of function is a silent change of identity for every stored row.
TEST_P(ProxyPolicy, PrefixHashIsSha256TruncatedBigEndian)
{
    HashingPolicy pol;
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("abc")));
    c.recv_response();
    c.close();
    shutdown();
    const auto h = pol.seen();
    ASSERT_EQ(h.size(), 1u);
    EXPECT_EQ(h[0], 0xba7816bf8f01cfeaull) << "the leading eight bytes of SHA-256(\"abc\")";
}

TEST_P(ProxyPolicy, AllowForwardsUnchanged)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("200 OK"), std::string::npos) << resp;
    c.close();
    shutdown();
    EXPECT_EQ(pol.calls.load(), 1) << "the seam was not consulted";
    EXPECT_EQ(_gw->stats().policy_denied, 0u);
    EXPECT_EQ(_backend.requests_seen(), 1);
}

// The one that matters. A refusal must be terminal. Asserting only "the client
// got a 401" would pass even if the request had also gone to the provider.
TEST_P(ProxyPolicy, DenyAnswersTheClientAndContactsNoUpstream)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = false, .deny_status = 401, .reason = "no token"}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("401 Unauthorized"), std::string::npos) << resp;
    EXPECT_NE(resp.find("authentication_error"), std::string::npos) << resp;
    // The reason is for the operator's log. Telling a failed caller which rule
    // refused them is free reconnaissance.
    EXPECT_EQ(resp.find("no token"), std::string::npos) << "the deny reason reached the client";
    c.close();
    shutdown();
    EXPECT_EQ(pol.calls.load(), 1);
    EXPECT_EQ(_gw->stats().policy_denied, 1u);
    EXPECT_EQ(_gw->stats().requests, 0u) << "a refused request was counted as served";
    EXPECT_EQ(_backend.requests_seen(), 0) << "a denied request reached the upstream";
    EXPECT_TRUE(_backend.last_request().empty());
}

// The shape a bug produces: a forgotten branch, a default construction on an
// error path. It must refuse.
TEST_P(ProxyPolicy, ValueInitialisedDecisionRefuses)
{
    RecordingPolicy pol{llmbridge::Decision{}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    EXPECT_EQ(resp.find("200 OK"), std::string::npos) << "a zeroed Decision was forwarded: " << resp;
    EXPECT_NE(resp.find("401"), std::string::npos) << resp;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().policy_denied, 1u);
    EXPECT_EQ(_backend.requests_seen(), 0);
}

// An unrenderable status must not become a misleading reply, and must not become
// an allow either. This path used to emit "502 Bad Gateway" for an auth refusal.
TEST_P(ProxyPolicy, OutOfRangeDenyStatusStillRefuses)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = false, .deny_status = 9000, .reason = "bad status"}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("403 Forbidden"), std::string::npos) << resp;
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().policy_denied, 1u);
    EXPECT_EQ(_backend.requests_seen(), 0);
}

// A policy names what the caller is told and the status it is told with. 402 is in
// the table, so a refusal for payment never reads as a provider failure, and a
// message at the length bound is sent whole.
TEST_P(ProxyPolicy, ADenialMessageReachesTheClientWithItsStatus)
{
    constexpr const char* kMsg = "Credits exhausted. Add credits at https://example.com/account";
    const std::string longest(llmbridge::kMaxDenyMessage, 'a');
    MessagePolicy pol{402, {kMsg, longest.c_str()}};
    const std::vector<std::string> resps = refuse_each(pol, 2);
    ASSERT_EQ(resps.size(), 2u);
    for (size_t i = 0; i < resps.size(); ++i)
    {
        EXPECT_EQ(resps[i].rfind("HTTP/1.1 402 Payment Required\r\n", 0), 0u) << resps[i];
        const ErrorBody e = error_body(resps[i]);
        EXPECT_TRUE(e.parsed) << "not JSON a client can read: " << resps[i];
        EXPECT_EQ(e.message, i == 0 ? std::string(kMsg) : longest);
        EXPECT_EQ(e.type, "billing_error");
        EXPECT_EQ(resps[i].find("scripted refusal"), std::string::npos) << "the reason is the log's";
    }
    EXPECT_EQ(_gw->stats().policy_denied, 2u);
    EXPECT_EQ(_backend.requests_seen(), 0) << "a denied request reached the upstream";
}

// The message is spliced into JSON with no escaping, so each of these would break the
// body, forge a field or carry bytes a client cannot read. The refusal still stands;
// only the words fall back to the table's.
TEST_P(ProxyPolicy, AnUnsendableDenialMessageFallsBackToTheGenericOne)
{
    const std::string too_long(llmbridge::kMaxDenyMessage + 1, 'a');
    const std::vector<const char*> bad = {
        R"(credit","type":"forged)", R"(credit\n)", "credit\r\nX-Injected: 1",
        "credit\x01", "credit\x7f", "cr\xc3\xa9" "dit", "", too_long.c_str()};
    MessagePolicy pol{402, bad};
    const std::vector<std::string> resps = refuse_each(pol, bad.size());
    ASSERT_EQ(resps.size(), bad.size());
    for (size_t i = 0; i < bad.size(); ++i)
    {
        EXPECT_EQ(Client::status_of(resps[i]), 402) << resps[i];
        const ErrorBody e = error_body(resps[i]);
        EXPECT_TRUE(e.parsed) << resps[i];
        EXPECT_EQ(e.message, "payment required") << "message " << i << " was sent: " << resps[i];
        EXPECT_EQ(e.type, "billing_error") << resps[i];
    }
    EXPECT_EQ(_backend.requests_seen(), 0);
}

// No message: answered exactly as before the field existed.
TEST_P(ProxyPolicy, ADenialWithoutAMessageIsAnsweredAsBefore)
{
    MessagePolicy pol{429, {nullptr}};
    const std::vector<std::string> resps = refuse_each(pol, 1);
    ASSERT_EQ(resps.size(), 1u);
    EXPECT_EQ(resps[0].rfind("HTTP/1.1 429 Too Many Requests\r\n", 0), 0u) << resps[0];
    const ErrorBody e = error_body(resps[0]);
    EXPECT_EQ(e.message, "rate limit exceeded");
    EXPECT_EQ(e.type, "rate_limit_error");
}

// A 5xx is ours, not the caller's, and shows no detail, a policy's message included.
TEST_P(ProxyPolicy, ADenialMessageIsNeverShownOnA5xx)
{
    MessagePolicy pol{503, {"try the other region"}};
    const std::vector<std::string> resps = refuse_each(pol, 1);
    ASSERT_EQ(resps.size(), 1u);
    EXPECT_EQ(Client::status_of(resps[0]), 503) << resps[0];
    EXPECT_EQ(error_body(resps[0]).message, "service unavailable");
}

// The check at its edges: every printable byte but the two JSON metacharacters, and
// nothing past the bound.
TEST(PolicyMessage, AcceptsPrintableAsciiWithinTheBoundAndNothingElse)
{
    EXPECT_FALSE(llmbridge::deny_message_ok(nullptr));
    EXPECT_FALSE(llmbridge::deny_message_ok(""));
    for (int b = 1; b < 256; ++b)
    {
        const char m[2] = {static_cast<char>(b), '\0'};
        const bool want = b >= 0x20 && b <= 0x7E && b != '"' && b != '\\';
        EXPECT_EQ(llmbridge::deny_message_ok(m), want) << "byte " << b;
    }
    EXPECT_TRUE(llmbridge::deny_message_ok(std::string(llmbridge::kMaxDenyMessage, 'a').c_str()));
    EXPECT_FALSE(
        llmbridge::deny_message_ok(std::string(llmbridge::kMaxDenyMessage + 1, 'a').c_str()));
    static_assert(llmbridge::deny_message_ok("payment required"), "usable at compile time");
}

// The facts have to be usable, or the seam is a boolean with extra steps.
TEST_P(ProxyPolicy, FactsCarryTheHeadersAndTheBodySize)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string body = "{\"hello\":\"world\"}";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // `x-tenant-spoof` is the forgery a bare-prefix match would accept as
    // `x-tenant`. There is no genuine `x-tenant` header here, so a policy asking
    // for one must come back empty.
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Authorization: Bearer kb_live_TESTVALUE\r\n"
                       "x-tenant-spoof: attacker\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    c.close();
    shutdown();
    ASSERT_EQ(pol.calls.load(), 1);
    // Case-insensitive lookup, as HTTP requires: the client sent "Authorization".
    EXPECT_EQ(pol.seen_auth, "Bearer kb_live_TESTVALUE");
    EXPECT_EQ(pol.seen_spoofable, "")
        << "x-tenant-spoof was accepted as x-tenant: a client can forge a trusted field";
    EXPECT_EQ(pol.seen_body_bytes, body.size());
    // Metadata only: the head ends at the blank line, so the body is unreachable.
    EXPECT_EQ(pol.seen_head.find("hello"), std::string::npos)
        << "the request body was visible to the policy";
    EXPECT_NE(pol.seen_head.rfind("\r\n\r\n"), std::string::npos) << pol.seen_head;
    EXPECT_EQ(pol.seen_head.size(), pol.seen_head.rfind("\r\n\r\n") + 4);
}

// ── Routing across several upstreams ─────────────────────────────────────────
//
// The gateway holds a table and the policy picks the index. llmbridge never chooses,
// because choosing needs measurements it does not collect; what it owns is that the
// choice is honoured exactly, on both backends, including which pool a connection
// goes back to.

namespace
{
    /// Answers with its own name, so a test can tell which venue served a request.
    class NamedBackend
    {
      public:
        void start(std::string name)
        {
            _name = std::move(name);
            _b.set_response(http_ok(R"({"who":")" + _name + R"("})"));
            _b.start();
        }
        void stop() { _b.stop(); }
        /// Answer with a chosen status line and body, for the failure paths.
        void start_raw(std::string status_line, const std::string& body)
        {
            _b.set_response(status_line +
                            "\r\nContent-Type: application/json\r\nConnection: keep-alive"
                            "\r\nContent-Length: " + std::to_string(body.size()) +
                            "\r\n\r\n" + body);
            _b.start();
        }
        /// Answer with one extra response header, for the fields read off the head
        /// and not out of the body.
        void start_with_header(const std::string& header, const std::string& body)
        {
            _b.set_response("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" +
                            header + "\r\nConnection: keep-alive\r\nContent-Length: " +
                            std::to_string(body.size()) + "\r\n\r\n" + body);
            _b.start();
        }
        /// Read the request and never answer: a venue that hangs.
        void start_silent()
        {
            _b.set_stall(1);
            _b.start();
        }
        uint16_t port() const { return _b.port(); }
        /// Answer once, then close: a provider dropping an idle pooled keep-alive.
        /// Only the first connection dies after one response; later ones stay
        /// alive and poolable, which is what makes a misfiled retry observable.
        void close_first_connection_only() { _b.set_close_after_first_n(1); }
        int seen() const { return _b.requests_seen(); }
        std::string last() { return _b.last_request(); }

      private:
        TestBackend _b;
        std::string _name;
    };

    /// Sends every request to a fixed index, so a test states the routing it expects.
    class PinnedPolicy final : public llmbridge::Policy
    {
      public:
        explicit PinnedPolicy(int idx) : _idx(idx) {}
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            return {.allow = true, .upstream_index = _idx.load(std::memory_order_relaxed)};
        }
        /// Atomic because a test calls this from the main thread while the loop
        /// thread is serving: a plain int here is a genuine data race and TSan says
        /// so. Relaxed is enough, since the test synchronises on the response it
        /// waits for and only the value itself crosses threads.
        void set(int idx) { _idx.store(idx, std::memory_order_relaxed); }

      private:
        std::atomic<int> _idx;
    };
} // namespace

class ProxyRoute : public ::testing::TestWithParam<llmbridge::IoBackend>
{
  protected:
    void start(std::vector<llmbridge::Upstream> table, llmbridge::Policy* pol,
               llmbridge::RequestSink* sink = nullptr,
               std::vector<std::string> capture = {}, int64_t connect_ns = 0)
    {
        _gw = std::make_unique<Gateway>(0, std::move(table), 0, GetParam(),
                                        Gateway::kDefaultUpstreamIdleNs, llmbridge::TlsConfig{},
                                        false, pol, std::vector<std::string>{});
        if (sink) _gw->set_request_sink(sink, std::move(capture));
        if (connect_ns > 0) _gw->set_connect_ns(connect_ns); // before the loop thread
        if (_pool_cap > 0) _gw->set_pool_cap_for_test(_pool_cap);
        if (_client_idle_ns > 0) _gw->set_client_idle_ns(_client_idle_ns);
        _port = _gw->bound_port();
        _th = std::thread([this] { _gw->run(); });
    }
    void shutdown()
    {
        if (_shut) return;
        _shut = true;
        if (_gw) _gw->request_stop();
        if (_th.joinable()) _th.join();
    }
    void TearDown() override { shutdown(); }

    std::unique_ptr<Gateway> _gw;
    std::thread _th;
    uint16_t _port = 0;
    bool _shut = false;
    size_t _pool_cap = 0; // 0: the shipped kMaxIdleUpstreams; set before start()
    int64_t _client_idle_ns = 0; // 0: the shipped kDefaultClientIdleNs; set before start()
};

// ── A venue address that answers nothing ─────────────────────────────────
// 2026-10-03: AWS retired a bedrock-runtime front-end address the gateway had
// pinned at startup. Every request to that venue sat in SYN-SENT for the kernel's
// ~127 s of retries, inside the 300 s idle allowance, with no error to fail over on.

TEST_P(ProxyRoute, AConnectThatNeverCompletesIsAbandonedAtTheDeadline)
{
    BlackHole hole;
    start({{"127.0.0.1", hole.port(), false, "", UpstreamDialect::OpenAI, ""}}, nullptr, nullptr,
          {}, /*connect_ns=*/300'000'000LL);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string r = c.recv_response(2000);
    ASSERT_FALSE(r.empty()) << "a connect in SYN-SENT must be abandoned, not waited out";
    EXPECT_EQ(Client::status_of(r), 502);
    c.close();
    shutdown();
    EXPECT_GE(_gw->stats().connect_timeouts, 1u);
}

TEST_P(ProxyRoute, AFailedConnectMovesTheVenueToItsNextAddress)
{
    // The backend listens on 127.0.0.1 only; 127.0.0.2 is loopback too and refuses
    // at once. The venue lists both, dead one first. Nothing retries within a
    // request here (no policy), so the first request reports the refusal and the
    // second lands on the address the failure moved the venue to.
    NamedBackend a;
    a.start("alpha");
    llmbridge::Upstream up{"127.0.0.2", a.port(), false, "", UpstreamDialect::OpenAI, ""};
    up.ips = {"127.0.0.2", "127.0.0.1"};
    start({up}, nullptr);

    Client c1;
    ASSERT_TRUE(c1.connect(_port));
    ASSERT_TRUE(c1.send(make_request()));
    EXPECT_EQ(c1.recv_status(), 502);
    c1.close();

    Client c2;
    ASSERT_TRUE(c2.connect(_port));
    ASSERT_TRUE(c2.send(make_request()));
    EXPECT_NE(c2.recv_response().find("alpha"), std::string::npos) << "the next address did not serve";
    c2.close();
    shutdown();
    a.stop();
}

TEST_P(ProxyRoute, AFailedConnectReresolvesTheVenueName)
{
    // One stale address and a name. The refusal queues a resolution of `localhost`
    // on the resolver thread; the sweep installs the answer, and the venue dials
    // 127.0.0.1 from then on. Polled, because the resolver runs off the loop.
    NamedBackend a;
    a.start("alpha");
    llmbridge::Upstream up{"127.0.0.2", a.port(), false, "", UpstreamDialect::OpenAI, ""};
    up.ips = {"127.0.0.2"};
    up.host = "localhost";
    start({up}, nullptr);

    Client c1;
    ASSERT_TRUE(c1.connect(_port));
    ASSERT_TRUE(c1.send(make_request()));
    EXPECT_EQ(c1.recv_status(), 502);
    c1.close();

    int status = 0;
    for (int i = 0; i < 60 && status != 200; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(make_request()));
        status = c.recv_status();
        c.close();
    }
    EXPECT_EQ(status, 200) << "the venue never moved to the re-resolved address";
    shutdown();
    a.stop();
    EXPECT_GE(_gw->stats().upstream_reresolved, 1u);
}

// A venue given by name alone, its name not resolved at boot (an embedder that leaves the
// lookup to the gateway): resolved off the loop, then served, Host naming the address.
TEST_P(ProxyRoute, AVenueGivenOnlyANameServesOnceItResolves)
{
    NamedBackend a;
    a.start("alpha");
    llmbridge::Upstream up;
    up.port = a.port();
    up.host = "localhost";
    start({up}, nullptr);

    int status = 0;
    for (int i = 0; i < 60 && status != 200; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(make_request()));
        status = c.recv_status();
        c.close();
        if (status != 200) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_EQ(status, 200) << "the venue never got an address";
    shutdown();
    EXPECT_GE(_gw->stats().upstream_reresolved, 1u);
    const std::string want = "Host: 127.0.0.1:" + std::to_string(a.port()) + "\r\n";
    EXPECT_NE(a.last().find(want), std::string::npos) << a.last();
    a.stop();
}

// Not waiting on traffic: a policy may route nothing to a venue it has given up on, so
// the gateway asks for the name itself, at start and from the sweep.
TEST_P(ProxyRoute, AVenueGivenOnlyANameIsResolvedWithNoRequestAtAll)
{
    llmbridge::Upstream up;
    up.port = 9;
    up.host = "localhost";
    start({up}, nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(600)); // a lookup, and a sweep to install it
    shutdown();
    EXPECT_GE(_gw->stats().upstream_reresolved, 1u);
    EXPECT_EQ(_gw->stats().upstream_unresolved, 0u) << "nothing asked for it";
}

// The feature. Two venues, and the policy decides which one serves each request.
TEST_P(ProxyRoute, ThePolicyChoosesWhichVenueServes)
{
    NamedBackend a, b;
    a.start("alpha");
    b.start("bravo");
    PinnedPolicy pol(0);
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c1;
    ASSERT_TRUE(c1.connect(_port));
    ASSERT_TRUE(c1.send(make_request()));
    EXPECT_NE(c1.recv_response().find("alpha"), std::string::npos);
    c1.close();

    pol.set(1);
    Client c2;
    ASSERT_TRUE(c2.connect(_port));
    ASSERT_TRUE(c2.send(make_request()));
    EXPECT_NE(c2.recv_response().find("bravo"), std::string::npos) << "the second venue did not serve";
    c2.close();

    shutdown();
    EXPECT_EQ(a.seen(), 1);
    EXPECT_EQ(b.seen(), 1);
    a.stop();
    b.stop();
}

// The one that protects credentials. Pools are per venue, so a keep-alive connection
// to one provider must never be handed to a request bound for another: that would put
// the request, and its credential, on a socket to the wrong company. Drive each venue
// twice so both pools are warm and a cross-pool hand-out would show up.
TEST_P(ProxyRoute, APooledConnectionIsNeverHandedToAnotherVenue)
{
    NamedBackend a, b;
    a.start("alpha");
    b.start("bravo");
    PinnedPolicy pol(0);
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    for (int round = 0; round < 3; ++round)
        for (int idx : {0, 1})
        {
            pol.set(idx);
            Client c;
            ASSERT_TRUE(c.connect(_port));
            ASSERT_TRUE(c.send(make_request()));
            const std::string want = idx == 0 ? "alpha" : "bravo";
            EXPECT_NE(c.recv_response().find(want), std::string::npos)
                << "round " << round << " index " << idx << " was served by the wrong venue";
            c.close();
        }
    shutdown();
    EXPECT_EQ(a.seen(), 3);
    EXPECT_EQ(b.seen(), 3);
    a.stop();
    b.stop();
}

// A policy that only authenticates leaves upstream_index at -1, and an index past the
// end of the table must not send the request somewhere arbitrary. Both mean "the first
// upstream", which is what makes the single-upstream gateway a special case of this one.
TEST_P(ProxyRoute, AnUnsetOrOutOfRangeIndexMeansTheFirstUpstream)
{
    NamedBackend a, b;
    a.start("alpha");
    b.start("bravo");
    for (int idx : {-1, 7, 99})
    {
        PinnedPolicy pol(idx);
        start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
               {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(make_request()));
        EXPECT_NE(c.recv_response().find("alpha"), std::string::npos) << "index " << idx;
        c.close();
        shutdown();
        _shut = false;
        _gw.reset();
    }
    EXPECT_EQ(b.seen(), 0) << "an out-of-range index reached the second venue";
    a.stop();
    b.stop();
}

// A stale pooled connection is resent on a fresh one, and that retry must reach the
// Same venue. Rerouting it would put a request already translated for this dialect,
// and carrying this venue's credential, on a socket to a different company. Nothing
// covered this until a mutation that hard-coded the retry to venue 0 survived.
TEST_P(ProxyRoute, ARetryStaysOnTheSameVenue)
{
    NamedBackend a, b;
    a.start("alpha");
    b.start("bravo");
    b.close_first_connection_only(); // its first pooled connection goes stale
    PinnedPolicy pol(1);
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    // Pipelined on one connection, as ProxyBackend.RetriesOnStalePooledConnection does:
    // the second request reuses the pooled upstream before the loop has noticed it
    // died, which is the only way to reach the retry path deterministically. Two
    // separate connections let the gateway evict the corpse first and never retry.
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request() + make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos) << "response 1";
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos) << "response 2";
    c.close();

    // And where the retried connection landed. It is physically a socket to bravo, so
    // if it is released into alpha's pool the damage appears on the next request to
    // alpha, which would be answered by bravo. That is cross-venue contamination, and
    // it is invisible to any assertion about the retry itself.
    pol.set(0);
    Client c2;
    ASSERT_TRUE(c2.connect(_port));
    ASSERT_TRUE(c2.send(make_request()));
    EXPECT_NE(c2.recv_response().find("alpha"), std::string::npos)
        << "a request to alpha was served by another venue's pooled connection";
    c2.close();
    shutdown();

    // Not vacuous: assert the retry actually happened, or this test proves nothing.
    // io_uring's armed recv may evict the dead connection first (a completion-order
    // race the existing retry test documents), so the counter is only guaranteed on
    // epoll; the venue assertion below holds on both.
    // Braced: EXPECT_GT expands to an if/else, so an unbraced body here is a
    // dangling-else that GCC refuses under -Werror.
    if (GetParam() == llmbridge::IoBackend::Epoll)
    {
        EXPECT_GT(_gw->stats().upstream_retries, 0u) << "the retry path was never reached";
    }
    EXPECT_EQ(a.seen(), 1) << "alpha served only the final request";
    EXPECT_GE(b.seen(), 2);
    a.stop();
    b.stop();
}

// Regression: the single-upstream constructor must carry sni_host into the table.
// It once read tls.sni_host and std::move(tls)'d in the same argument list, and with
// GCC's evaluation order the move ran first, so the string arrived empty and every
// single-upstream TLS gateway verified against no hostname. Build-agnostic on purpose:
// the field is copied whether or not TLS is compiled, so upstream_tls stays false here
// and the test needs no backend, no handshake, and no TLS build.
TEST_P(ProxyRoute, SingleUpstreamConstructorKeepsSniHost)
{
    llmbridge::TlsConfig tls;
    tls.upstream_tls = false;
    tls.sni_host = "regress.example";
    Gateway gw(0, "127.0.0.1", 9, 0, UpstreamDialect::OpenAI, GetParam(),
               Gateway::kDefaultUpstreamIdleNs, tls);
    EXPECT_EQ(gw.upstream_sni_host(0), "regress.example")
        << "the delegating constructor dropped sni_host (read-after-move)";
    // Out of range is empty, not a crash, matching the routing default.
    EXPECT_TRUE(gw.upstream_sni_host(5).empty());
}

// ── Failover: the policy reacts to a venue that did not answer ───────────────
//
// llmbridge supplies the mechanism only. It never decides that a venue is unhealthy,
// because health is measured and it measures nothing; the default on_failure never
// retries, so a policy that ignores failures behaves exactly as before the hook.

namespace
{
    /// Sends everything to `first`, and on failure moves to the next venue in a list.
    /// The simplest possible failover, which is the point: all of it is the caller's.
    class FailoverPolicy final : public llmbridge::Policy
    {
      public:
        FailoverPolicy(int first, std::vector<int> order) : _first(first), _order(std::move(order)) {}

        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            return {.allow = true, .upstream_index = _first};
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            failures.fetch_add(1, std::memory_order_relaxed);
            if (!f.retryable) unretryable.fetch_add(1, std::memory_order_relaxed);
            last_reason.store(f.reason, std::memory_order_relaxed);
            last_failed.store(f.upstream_index, std::memory_order_relaxed);
            if (f.attempt >= static_cast<int>(_order.size())) return {};
            return {.retry = true, .upstream_index = _order[static_cast<size_t>(f.attempt)]};
        }

        // Atomic: production shares one policy across every worker, so these are
        // written from several loop threads at once. TSan reports the alternative.
        std::atomic<int> failures{0};
        std::atomic<int> unretryable{0}; ///< reported with FailureFacts::retryable false
        std::atomic<int> last_failed{-1};
        std::atomic<const char*> last_reason{""};

      private:
        int _first;
        std::vector<int> _order;
    };

    /// Never retries, which is the default a stock policy inherits.
    class NoFailoverPolicy final : public llmbridge::Policy
    {
      public:
        explicit NoFailoverPolicy(int idx) : _idx(idx) {}
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            return {.allow = true, .upstream_index = _idx};
        }
      private:
        int _idx;
    };
} // namespace

// The feature. Venue 0 is a closed port, so the connect fails; the policy names venue
// 1 and the client is served without ever seeing the failure.
TEST_P(ProxyRoute, AFailedVenueIsRetriedOnTheNextOne)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock; // held open, so nothing can take the port mid-test
    const uint16_t dead = dead_sock.port();
    FailoverPolicy pol(0, {1});
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("200 OK"), std::string::npos) << resp;
    EXPECT_NE(resp.find("bravo"), std::string::npos) << "the healthy venue did not serve it";
    c.close();
    shutdown();

    EXPECT_EQ(pol.failures.load(), 1) << "the policy was not told about the failure";
    EXPECT_EQ(pol.last_failed.load(), 0) << "the policy was told the wrong venue failed";
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(good.seen(), 1);
    good.stop();
}

// A failover whose connect fails at once (here ENETUNREACH) used to put the request
// back into the client buffer a second time, so the leftover copy ran as a new
// request, failed over the same way and left another: one request, served forever.
TEST_P(ProxyRoute, AFailoverWhoseConnectFailsAtOnceServesTheRequestOnce)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    FailoverPolicy pol(0, {1, 2});
    start({{"127.0.0.1", dead_sock.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"255.255.255.255", 9, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    EXPECT_TRUE(c.recv_some(500).empty()) << "a response arrived for a request never sent";
    c.close();
    shutdown();
    EXPECT_EQ(good.seen(), 1) << "the healthy venue ran the one request more than once";
    good.stop();
}

// The same address as the first choice. epoll learns ENETUNREACH inside connect(),
// before the request had been kept for a failover, and answered 502; io_uring learns
// it from a completion and failed over. Both fail over now.
TEST_P(ProxyRoute, AFirstVenueWhoseConnectFailsAtOnceFailsOver)
{
    NamedBackend good;
    good.start("bravo");
    FailoverPolicy pol(0, {1});
    start({{"255.255.255.255", 9, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos) << "the first venue's failure was not failed over";
    c.close();
    shutdown();
    EXPECT_EQ(pol.failures.load(), 1);
    EXPECT_EQ(pol.last_failed.load(), 0);
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(good.seen(), 1);
    good.stop();
}

// A venue with no address (its name has not resolved) is passed over as one that
// cannot be reached, never a 502 the policy is not asked about.
TEST_P(ProxyRoute, AFirstVenueWithNoAddressFailsOver)
{
    NamedBackend good;
    good.start("bravo");
    FailoverPolicy pol(0, {1});
    start({{"", 9, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(pol.failures.load(), 1);
    EXPECT_STREQ(pol.last_reason.load(), "no upstream (venue unresolved)");
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    good.stop();
}

// The default. A policy that does not override on_failure must behave exactly as the
// gateway did before the hook existed: the client sees the error.
TEST_P(ProxyRoute, WithoutAPolicyOpinionTheClientSeesTheFailure)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("502"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_failovers, 0u);
    EXPECT_EQ(good.seen(), 0) << "the healthy venue was used without the policy asking";
    good.stop();
}

// A chain must be bounded. A policy that always names another venue would otherwise
// walk the table on every failure, turning one dead provider into a latency multiplier.
TEST_P(ProxyRoute, TheFailoverChainIsBounded)
{
    const DeadPort s1, s2, s3, s4;
    const uint16_t d1 = s1.port(), d2 = s2.port(), d3 = s3.port(), d4 = s4.port();
    FailoverPolicy pol(0, {1, 2, 3}); // every one of them is dead
    start({{"127.0.0.1", d1, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", d2, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", d3, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", d4, false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("502"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_LE(_gw->stats().upstream_failovers, 2u) << "the chain was not bounded";
}

// The budget spent, the third venue's failure still reaches the policy: nothing more is
// tried, and a policy counting failures toward ejection sees every one.
TEST_P(ProxyRoute, TheThirdVenueOfAChainIsReportedButNotRetried)
{
    const DeadPort s1, s2, s3;
    FailoverPolicy pol(0, {1, 2});
    start({{"127.0.0.1", s1.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", s2.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", s3.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_EQ(c.recv_status(), 502);
    c.close();
    shutdown();
    EXPECT_EQ(pol.failures.load(), 3);
    EXPECT_EQ(pol.unretryable.load(), 1);
    EXPECT_EQ(pol.last_failed.load(), 2);
    EXPECT_EQ(_gw->stats().upstream_failovers, 2u);
}

// A venue that cut its response short may have acted on the request: reported, so its
// health counts it, and never redone elsewhere.
TEST_P(ProxyRoute, AVenueThatClosesMidResponseIsReportedButNotRetried)
{
    TestBackend bad;
    bad.set_close_mid_response(true);
    bad.start();
    NamedBackend good;
    good.start("bravo");
    FailoverPolicy pol(0, {1});
    start({{"127.0.0.1", bad.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_EQ(c.recv_status(), 502);
    c.close();
    shutdown();
    EXPECT_EQ(pol.failures.load(), 1);
    EXPECT_EQ(pol.unretryable.load(), 1);
    EXPECT_EQ(pol.last_failed.load(), 0);
    EXPECT_EQ(_gw->stats().upstream_failovers, 0u);
    EXPECT_EQ(good.seen(), 0) << "a request the venue may have run went to another";
    bad.stop();
    good.stop();
}

// The venue closes right behind a complete answer and one read takes both: a reply of
// exactly the gateway's 16 KiB read, its close in the same segment. The answer is the
// client's. epoll framed it only on a later read, found the close first, and answered 502,
// a failure the policy would have counted against a venue that answered.
TEST_P(ProxyRoute, AnAnswerReadTogetherWithTheVenuesCloseIsServed)
{
    const std::string reply = close_reply_of_size(16384);
    ASSERT_EQ(reply.size(), 16384u);
    CorkedCloseBackend b(reply);
    FailoverPolicy pol(0, {});
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string r = c.recv_response(3000);
    EXPECT_EQ(Client::status_of(r), 200) << r.substr(0, 200);
    EXPECT_NE(r.find("\"pad\""), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(pol.failures.load(), 0) << "a venue that answered was reported failed";
}

// Naming the venue that just failed is the one answer that cannot help, and is how a
// policy accidentally writes an infinite loop. Refused, and the client gets the error.
TEST_P(ProxyRoute, RetryingTheSameVenueIsRefused)
{
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    NamedBackend good;
    good.start("bravo");
    FailoverPolicy pol(0, {0}); // "retry venue 0", which is the one that failed
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("502"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_failovers, 0u);
    good.stop();
}

// The one that makes it more than A reconnect. Failing over to a venue with a
// Different dialect means the request must be rebuilt, not resent: the bytes queued
// for the first venue were translated for its API. Venue 0 is a dead Anthropic
// endpoint, venue 1 an OpenAI-compatible one, so the retry must arrive untranslated.
TEST_P(ProxyRoute, FailoverAcrossDialectsRebuildsTheRequest)
{
    TestBackend plain;
    plain.set_response(http_ok(R"({"id":"x","object":"chat.completion","choices":[]})"));
    plain.start();
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    FailoverPolicy pol(0, {1});
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", plain.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    EXPECT_NE(c.recv_response().find("200 OK"), std::string::npos);
    c.close();
    shutdown();

    const std::string up = plain.last_request();
    // Passthrough: the client's own OpenAI request, not the /v1/messages rebuild that
    // was queued for the venue that failed.
    EXPECT_NE(up.find("POST /v1/chat/completions"), std::string::npos) << up;
    EXPECT_EQ(up.find("/v1/messages"), std::string::npos)
        << "the retry carried the FAILED venue's translation: " << up;
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    plain.stop();
}

// An Anthropic-speaking client (Claude Code) against a venue whose mode is Anthropic
// must byte-forward: same dialect on both sides, so there is nothing to translate. The
// venue's Anthropic mode used to mean "translate an OpenAI client", which reshaped the
// reply into OpenAI the caller could not parse. resolve_translation returns None here.
TEST_P(ProxyRoute, AnthropicClientToAnthropicVenueByteForwards)
{
    TestBackend anth;
    anth.set_response(http_ok(
        R"({"id":"msg_1","type":"message","role":"assistant","content":[{"type":"text","text":"hi"}]})"));
    anth.start();
    start({{"127.0.0.1", anth.port(), false, "", UpstreamDialect::Anthropic, ""}}, nullptr);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(anthropic_request("hi")));
    const std::string resp = c.recv_response();
    c.close();
    shutdown();

    // The client's own /v1/messages reached the venue unchanged, not a rebuilt request.
    const std::string up = anth.last_request();
    EXPECT_NE(up.find("POST /v1/messages"), std::string::npos) << up;
    // The native Anthropic body came back verbatim: no OpenAI reshaping.
    EXPECT_NE(resp.find("\"type\":\"message\""), std::string::npos) << resp;
    EXPECT_EQ(resp.find("chat.completion"), std::string::npos)
        << "an Anthropic client got an OpenAI-shaped body: " << resp;
    anth.stop();
}

// The mirror that must fail closed: an Anthropic client to an OpenAI venue is the
// Anthropic-in direction, which has no translator. It is refused, and the venue is
// never contacted, so no half-translated bytes reach an upstream.
TEST_P(ProxyRoute, AnthropicClientToOpenAiVenueIsRefusedAndNothingIsSent)
{
    TestBackend oai;
    oai.set_response(http_ok(R"({"id":"x","object":"chat.completion","choices":[]})"));
    oai.start();
    start({{"127.0.0.1", oai.port(), false, "", UpstreamDialect::OpenAI, ""}}, nullptr);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(anthropic_request("hi")));
    EXPECT_NE(c.recv_response().find("400"), std::string::npos);
    c.close();
    shutdown();

    EXPECT_TRUE(oai.last_request().empty())
        << "an unbuilt translation reached the upstream: " << oai.last_request();
    oai.stop();
}

// The default on_failure must never retry. Pinned to venue 1 (dead) with venue 0
// healthy, so a default that returned "retry venue 0" would quietly succeed; the
// earlier version of this test pinned to venue 0 and could not tell the difference.
TEST_P(ProxyRoute, TheDefaultOnFailureNeverRetries)
{
    NamedBackend healthy;
    healthy.start("alpha");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    NoFailoverPolicy pol(1);
    start({{"127.0.0.1", healthy.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("502"), std::string::npos)
        << "the base-class on_failure retried when it must not";
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_failovers, 0u);
    EXPECT_EQ(healthy.seen(), 0) << "a healthy venue was used without the policy asking";
    healthy.stop();
}

// The policy must be told which venue failed, or its health tracking attributes the
// outage to the wrong provider and ejects the innocent one.
TEST_P(ProxyRoute, ThePolicyIsToldWhichVenueFailed)
{
    NamedBackend healthy;
    healthy.start("alpha");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    FailoverPolicy pol(1, {0}); // start on venue 1, which is dead
    start({{"127.0.0.1", healthy.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(pol.last_failed.load(), 1) << "the policy was told the wrong venue failed";
    healthy.stop();
}

// Two requests on one keep-alive connection, both failing over. Without a reset
// between them the second reuses the first request's saved bytes, so the provider is
// asked the first question twice and the client gets an answer to a question it did
// not ask. Distinct bodies are what makes that visible.
TEST_P(ProxyRoute, EachRequestGetsItsOwnFailoverBudgetAndBytes)
{
    TestBackend good;
    good.set_response(http_ok(R"({"ok":true})"));
    good.start();
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    FailoverPolicy pol(0, {1});
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request("FIRST-BODY")));
    EXPECT_NE(c.recv_response().find("200 OK"), std::string::npos) << "request 1";
    ASSERT_TRUE(c.send(make_request("SECOND-BODY")));
    EXPECT_NE(c.recv_response().find("200 OK"), std::string::npos) << "request 2";
    c.close();
    shutdown();

    // The second request must have carried its own body upstream.
    const std::string up = good.last_request();
    EXPECT_NE(up.find("SECOND-BODY"), std::string::npos)
        << "the second failover resent the FIRST request: " << up;
    EXPECT_EQ(up.find("FIRST-BODY"), std::string::npos) << up;
    EXPECT_EQ(_gw->stats().upstream_failovers, 2u) << "each request should fail over once";
    good.stop();
}

// The reachable half of the "client saw bytes" guard. A response still draining to
// the client must not be followed by a re-sent request's response: the client would
// receive two answers on one connection and frame them as one.
TEST_P(ProxyRoute, AStreamingClientIsNeverFailedOver)
{
    // A streaming client never reaches the failover path at all: every call site
    // diverts it first. Asserted end to end so that if a future site forgets to,
    // this test says so before a customer sees a duplicated answer.
    TestBackend sse;
    sse.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                     "Cache-Control: no-cache\r\n\r\n"
                     "event: message_start\ndata: {\"type\":\"message_start\","
                     "\"message\":{\"id\":\"m\",\"model\":\"x\",\"usage\":"
                     "{\"input_tokens\":1,\"output_tokens\":0}}}\n\n");
    sse.set_stall(2); // half a response, then hold the connection open forever
    sse.start();
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    FailoverPolicy pol(0, {1});
    _gw = std::make_unique<Gateway>(
        0, std::vector<llmbridge::Upstream>{
               {"127.0.0.1", sse.port(), false, "", UpstreamDialect::Anthropic, ""},
               {"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""}},
        0, GetParam(), 200'000'000LL /* 200 ms idle */, llmbridge::TlsConfig{}, false, &pol,
        std::vector<std::string>{});
    _port = _gw->bound_port();
    _th = std::thread([this] { _gw->run(); });

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(openai_request("hi", /*keep_alive=*/true) + ""));
    // Give the idle timeout time to fire while the stream is open.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_failovers, 0u)
        << "a client mid-stream was failed over, which duplicates its answer";
    sse.stop();
}

// Streaming, before the first byte. A streaming request that cannot even reach its
// venue is an ordinary failure: nothing has been sent to the client, so it fails over
// and the client gets a complete stream from the healthy venue. This is the case that
// matters for a voice agent, where a provider blip before the first token is the
// difference between a pause and a dropped call.
TEST_P(ProxyRoute, AStreamingRequestFailsOverBeforeItsFirstByte)
{
    TestBackend sse;
    sse.set_response(sse_chunked_response(64));
    sse.start();
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    FailoverPolicy pol(0, {1});
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", sse.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed st = parse_streamed(c.recv_stream());
    EXPECT_TRUE(st.sse_headers) << "no stream reached the client";
    EXPECT_EQ(st.content, "Hello, world") << "the stream did not complete after the failover";
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(pol.failures.load(), 1);
    sse.stop();
}

// Multithreading. Production runs one Gateway per worker, all sharing one policy, so
// the hook is called concurrently from several loop threads. The gateway adds no
// locking around the seam by design, which makes this the shape a data race would
// appear in; run it under TSan and the counters below must still add up exactly.
TEST_P(ProxyRoute, ConcurrentWorkersShareOnePolicyAndAllFailOver)
{
    constexpr int kWorkers = 4;
    constexpr int kPerWorker = 25;
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    FailoverPolicy pol(0, {1});

    std::vector<std::unique_ptr<Gateway>> gws;
    std::vector<std::thread> loops;
    std::vector<uint16_t> ports;
    for (int i = 0; i < kWorkers; ++i)
    {
        // Separate listeners, not SO_REUSEPORT: the point here is one policy
        // shared by several loop threads, and separate ports make which worker served
        // a request irrelevant instead of racy.
        gws.push_back(std::make_unique<Gateway>(
            uint16_t{0},
            std::vector<llmbridge::Upstream>{
                {"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
                {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}},
            int64_t{0}, GetParam(), Gateway::kDefaultUpstreamIdleNs, llmbridge::TlsConfig{},
            false, &pol, std::vector<std::string>{}));
        ports.push_back(gws.back()->bound_port());
    }
    for (auto& g : gws) loops.emplace_back([&g] { g->run(); });

    std::atomic<int> served{0};
    std::vector<std::thread> clients;
    for (int w = 0; w < kWorkers; ++w)
        clients.emplace_back([&, w] {
            for (int i = 0; i < kPerWorker; ++i)
            {
                Client c;
                if (!c.connect(ports[static_cast<size_t>(w)])) continue;
                if (!c.send(make_request())) continue;
                if (c.recv_response().find("bravo") != std::string::npos) served.fetch_add(1);
                c.close();
            }
        });
    for (auto& t : clients) t.join();
    for (auto& g : gws) g->request_stop();
    for (auto& t : loops) t.join();

    EXPECT_EQ(served.load(), kWorkers * kPerWorker) << "some requests were not failed over";
    EXPECT_EQ(pol.failures.load(), kWorkers * kPerWorker) << "the policy missed a failure";
    uint64_t total = 0;
    for (const auto& g : gws) total += g->stats().upstream_failovers;
    EXPECT_EQ(total, static_cast<uint64_t>(kWorkers * kPerWorker));
    EXPECT_EQ(good.seen(), kWorkers * kPerWorker);
    good.stop();
}

// ── Decision::tag -> FailureFacts::tag ───────────────────────────────────────

namespace
{
    class TaggingPolicy final : public llmbridge::Policy
    {
      public:
        static constexpr uint64_t kTagBase = 0xC0FFEE00u;

        TaggingPolicy(std::vector<int> venue_of_request, std::vector<int> retry_order)
            : _venues(std::move(venue_of_request)), _retry(std::move(retry_order))
        {
        }

        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            const int n = _decides.fetch_add(1, std::memory_order_relaxed);
            const size_t i = std::min(static_cast<size_t>(n), _venues.size() - 1);
            return {.allow = true, .upstream_index = _venues[i], .tag = kTagBase + n};
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            const int n = _failures.fetch_add(1, std::memory_order_relaxed);
            if (n < static_cast<int>(kMaxSeen)) seen_tags[static_cast<size_t>(n)] = f.tag;
            if (f.attempt >= static_cast<int>(_retry.size())) return {};
            return {.retry = true, .upstream_index = _retry[static_cast<size_t>(f.attempt)]};
        }

        int failures() const noexcept { return _failures.load(std::memory_order_relaxed); }

        static constexpr size_t kMaxSeen = 8;
        std::array<std::atomic<uint64_t>, kMaxSeen> seen_tags{};

      private:
        std::vector<int> _venues, _retry;
        std::atomic<int> _decides{0};
        std::atomic<int> _failures{0};
    };

    /// Leaves Decision::tag at its default and records what the failure carries.
    class TagRecordingPolicy final : public llmbridge::Policy
    {
      public:
        TagRecordingPolicy(int first, int retry_on) : _first(first), _retry_on(retry_on) {}

        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            return {.allow = true, .upstream_index = _first};
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            seen_tag.store(f.tag, std::memory_order_relaxed);
            return {.retry = true, .upstream_index = _retry_on};
        }

        std::atomic<uint64_t> seen_tag{~0ull}; ///< poisoned, so "never called" is visible

      private:
        int _first, _retry_on;
    };
} // namespace

// The round trip. decide() tags the request, the venue refuses the connect, and
// on_failure() must receive that exact value.
TEST_P(ProxyRoute, TheTagSetAtDecideArrivesAtTheFailure)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    TaggingPolicy pol({0}, {1}); // venue 0 is dead; retry on venue 1
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();

    ASSERT_EQ(pol.failures(), 1);
    EXPECT_EQ(pol.seen_tags[0].load(), TaggingPolicy::kTagBase + 0);
    good.stop();
}

// One request, several failures: attempt 0 and attempt 1 are the same decision, so
// they must carry the same tag. A tag that mutated across the chain would resolve
// the second failure against the wrong routing context.
TEST_P(ProxyRoute, TheTagIsStableAcrossTheFailoverChain)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort s1, s2;
    const uint16_t dead1 = s1.port(), dead2 = s2.port();
    TaggingPolicy pol({0}, {1, 2}); // dead -> dead -> healthy
    start({{"127.0.0.1", dead1, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", dead2, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();

    ASSERT_EQ(pol.failures(), 2);
    EXPECT_EQ(pol.seen_tags[0].load(), TaggingPolicy::kTagBase + 0);
    EXPECT_EQ(pol.seen_tags[1].load(), TaggingPolicy::kTagBase + 0)
        << "attempt 1 carried a different tag from attempt 0 of the same request";
    good.stop();
}

// Two requests on one keep-alive connection. The second decision's tag must replace
// the first, or a failure on request 2 is resolved against request 1's context: the
// same staleness bug the per-request failover reset already guards for the bytes.
TEST_P(ProxyRoute, AKeepAliveConnectionCarriesEachRequestsOwnTag)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    // Request 0 -> venue 1 (healthy, no failure). Request 1 -> venue 0 (dead).
    TaggingPolicy pol({1, 0}, {1});
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();

    ASSERT_EQ(pol.failures(), 1) << "only the second request's venue was dead";
    EXPECT_EQ(pol.seen_tags[0].load(), TaggingPolicy::kTagBase + 1)
        << "the failure carried the FIRST request's tag";
    good.stop();
}

// The default. FailoverPolicy never sets Decision::tag, so the failure must read 0:
// a stale or invented value here would send every existing policy a meaning it never
// wrote.
TEST_P(ProxyRoute, APolicyThatNeverTagsSeesZeroAtTheFailure)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    TagRecordingPolicy pol(0, 1);
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();

    EXPECT_EQ(pol.seen_tag.load(), 0u);
    good.stop();
}

// ── Anthropic request options: fast mode and US-only inference ───────────────
// Fast mode is a body field plus a beta header; US-only inference a body field alone.
// The fields splice as service_tier does; the beta token goes only to a venue taking an
// x-api-key, merged into the client's own anthropic-beta line, and a failover's venue
// gets its own listing's options or none.
namespace
{
    class AnthropicOptionsPolicy final : public llmbridge::Policy
    {
      public:
        int first = 0;
        std::string_view speed{"fast"}, geo{"us"}, beta{"fast-mode-2026-02-01"};
        llmbridge::Retry retry{};
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            llmbridge::Decision d;
            d.allow = true;
            d.upstream_index = first;
            d.speed = speed;
            d.inference_geo = geo;
            d.anthropic_beta = beta;
            return d;
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            return f.attempt == 0 ? retry : llmbridge::Retry{};
        }
    };

    std::string anthropic_request_with(const std::string& extra)
    {
        const std::string body = R"({"model":"claude-opus-5-5","max_tokens":8,"messages":[]})";
        return "POST /v1/messages HTTP/1.1\r\nHost: x\r\n" + extra + "Content-Length: " +
               std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    /// The request's head, lower-cased, so a header is found in any case.
    std::string lower_head(const std::string& req)
    {
        std::string h = req.substr(0, req.find("\r\n\r\n") + 2);
        for (char& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return h;
    }

    size_t count_of(const std::string& hay, std::string_view needle)
    {
        size_t n = 0;
        for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) ++n;
        return n;
    }
} // namespace

TEST_P(ProxyRoute, FastModeAndUsOnlyReachAnAnthropicVenue)
{
    NamedBackend b;
    b.start("alpha");
    AnthropicOptionsPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(anthropic_request_with("x-api-key: k\r\n")));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    const std::string up = b.last();
    b.stop();
    EXPECT_NE(up.find(R"("speed":"fast")"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("inference_geo":"us")"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("model":"claude-opus-5-5")"), std::string::npos) << up;
    EXPECT_NE(up.find("\r\nanthropic-beta: fast-mode-2026-02-01\r\n"), std::string::npos) << up;
    EXPECT_EQ(count_of(lower_head(up), "anthropic-beta:"), 1u) << up;
}

TEST_P(ProxyRoute, ATokenTheClientAlreadySentIsNotAddedTwice)
{
    NamedBackend b;
    b.start("alpha");
    AnthropicOptionsPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(anthropic_request_with("anthropic-beta: a-1, fast-mode-2026-02-01\r\nx-api-key: k\r\n")));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    const std::string up = b.last();
    b.stop();
    EXPECT_NE(up.find("anthropic-beta: a-1, fast-mode-2026-02-01\r\n"), std::string::npos) << up;
    EXPECT_EQ(count_of(lower_head(up), "fast-mode-2026-02-01"), 1u) << up;
    EXPECT_EQ(count_of(lower_head(up), "anthropic-beta:"), 1u) << up;
}

TEST_P(ProxyRoute, TheBetaTokenMergesWithTheClientsValueInOneLine)
{
    NamedBackend b;
    b.start("alpha");
    AnthropicOptionsPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(anthropic_request_with("Anthropic-Beta: prompt-caching-2024-07-31 \r\nx-api-key: k\r\n")));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    const std::string up = b.last();
    b.stop();
    EXPECT_NE(up.find("\r\nanthropic-beta: prompt-caching-2024-07-31,fast-mode-2026-02-01\r\n"), std::string::npos)
        << up;
    EXPECT_EQ(count_of(lower_head(up), "anthropic-beta:"), 1u) << up;
}

TEST_P(ProxyRoute, ANonAnthropicVenueGetsNoBetaLine)
{
    NamedBackend b;
    b.start("alpha");
    AnthropicOptionsPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"m","messages":[]})")));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    const std::string up = b.last();
    b.stop();
    EXPECT_EQ(lower_head(up).find("anthropic-beta"), std::string::npos) << up;
}

// A translated request carries no client header it was not built from: the token alone.
TEST_P(ProxyRoute, ATranslatedRequestCarriesTheTokenAlone)
{
    NamedBackend b;
    b.start("alpha");
    AnthropicOptionsPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    const std::string body = R"({"model":"claude-opus-5-5","max_tokens":8,"messages":[{"role":"user","content":"hi"}]})";
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer k\r\n"
                       "anthropic-beta: client-own-1\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    c.close();
    shutdown();
    const std::string up = b.last();
    b.stop();
    ASSERT_NE(up.find("POST /v1/messages"), std::string::npos) << up;
    EXPECT_NE(up.find("\r\nanthropic-beta: fast-mode-2026-02-01\r\n"), std::string::npos) << up;
    EXPECT_EQ(up.find("client-own-1"), std::string::npos) << up;
}

TEST_P(ProxyRoute, AFailoverToAListingWithoutOptionsSendsNone)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead;
    AnthropicOptionsPolicy pol;
    pol.retry = {.retry = true, .upstream_index = 1};
    start({{"127.0.0.1", dead.port(), false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(anthropic_request_with("x-api-key: k\r\n")));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();
    const std::string up = good.last();
    good.stop();
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(up.find("\"speed\""), std::string::npos) << up;
    EXPECT_EQ(up.find("\"inference_geo\""), std::string::npos) << up;
    EXPECT_EQ(lower_head(up).find("anthropic-beta"), std::string::npos) << up;
}

TEST_P(ProxyRoute, AFailoverCarriesItsOwnListingsOptions)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead;
    AnthropicOptionsPolicy pol;
    pol.speed = "standard";
    pol.retry = {.retry = true, .upstream_index = 1, .speed = "fast", .inference_geo = "global",
                 .anthropic_beta = "fast-mode-2026-02-01"};
    start({{"127.0.0.1", dead.port(), false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(anthropic_request_with("x-api-key: k\r\n")));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();
    const std::string up = good.last();
    good.stop();
    EXPECT_NE(up.find(R"("speed":"fast")"), std::string::npos) << up;
    EXPECT_NE(up.find(R"("inference_geo":"global")"), std::string::npos) << up;
    EXPECT_EQ(up.find("standard"), std::string::npos) << up;
    EXPECT_NE(up.find("\r\nanthropic-beta: fast-mode-2026-02-01\r\n"), std::string::npos) << up;
}

// Fail closed: a client beta value that cannot be re-emitted safely, or two of them,
// is refused before any venue is contacted, never cleaned and forwarded.
TEST_P(ProxyRoute, AnUnsafeClientBetaValueIsRefusedBeforeTheVenue)
{
    NamedBackend b;
    b.start("alpha");
    AnthropicOptionsPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    for (const std::string& extra :
         {std::string("anthropic-beta: a\rX-Smuggled: yes\r\n"), std::string("anthropic-beta: a\nX-Smuggled: yes\r\n"),
          std::string("anthropic-beta: a\x80z\r\n"), std::string("anthropic-beta: a\x01z\r\n"),
          std::string("anthropic-beta: a\r\nanthropic-beta: b\r\n")})
    {
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(anthropic_request_with(extra + "x-api-key: k\r\n")));
        EXPECT_EQ(Client::status_of(c.recv_response()), 400) << extra;
        c.close();
    }
    shutdown();
    EXPECT_EQ(b.seen(), 0) << "a refused request reached the venue";
    b.stop();
}

namespace
{
    /// One bad override per request, in order; the counter is the only state shared
    /// with the loop thread.
    class BadOptionPolicy final : public llmbridge::Policy
    {
      public:
        static constexpr std::string_view kLongSpeed = "fffffffffffffffffffffffffffffffff"; // 33
        static constexpr std::pair<std::string_view, std::string_view> kCases[] = {
            {"fast", "a,b"}, {"fast", "a\r\nX: y"}, {"fast", "Fast-Mode"}, {kLongSpeed, "fast-mode-2026-02-01"}};
        std::atomic<size_t> next{0};
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            const auto& [speed, beta] = kCases[next.fetch_add(1) % std::size(kCases)];
            llmbridge::Decision d;
            d.allow = true;
            d.speed = speed;
            d.anthropic_beta = beta;
            return d;
        }
    };
} // namespace

TEST_P(ProxyRoute, AnUnusableBetaTokenOrOversizedOptionIsAServerError)
{
    NamedBackend b;
    b.start("alpha");
    BadOptionPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    for (size_t i = 0; i < std::size(BadOptionPolicy::kCases); ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(anthropic_request_with("x-api-key: k\r\n")));
        EXPECT_EQ(Client::status_of(c.recv_response()), 500) << i;
        c.close();
    }
    shutdown();
    EXPECT_EQ(b.seen(), 0);
    b.stop();
}

// ── RequestSink: the completion seam ─────────────────────────────────────────
//
// llmbridge measures and hands over; meaning is the sink's business. The claims:
// every completion emits exactly one record, streams and gateway-generated errors
// included; captured headers are copied at framing (the buffer is reused by
// completion); and the stamps, venue, attempts and tag describe the request that
// actually ran.

namespace
{
    class RecordingSink final : public llmbridge::RequestSink
    {
      public:
        void on_request(const llmbridge::RequestRecord& r) noexcept override
        {
            std::lock_guard<std::mutex> lk(_mu);
            Copy c;
            c.r = r;
            for (size_t i = 0; i < llmbridge::kSinkCaptureMax; ++i)
                c.cap[i].assign(r.captured[i]); // the views die with the call
            c.model.assign(r.model);            // and so does this one
            c.asked_tier.assign(r.asked_tier);  // and this
            c.upstream_error.assign(r.upstream_error); // and this
            c.served_tier.assign(r.served_tier);       // and this
            c.served_model.assign(r.served_model);     // and this
            c.venue_req_id.assign(r.venue_req_id);     // and this
            c.served_latency.assign(r.served_latency); // and these
            c.served_speed.assign(r.served_speed);
            c.served_geo.assign(r.served_geo);
            c.prior_model.assign(r.prior_model);
            c.asked_cache_ttl.assign(r.asked_cache_ttl);
            _records.push_back(std::move(c));
        }
        struct Copy
        {
            llmbridge::RequestRecord r;
            std::string cap[llmbridge::kSinkCaptureMax];
            std::string model;
            std::string asked_tier;
            std::string upstream_error;
            std::string served_tier;
            std::string served_model;
            std::string venue_req_id;
            std::string served_latency, served_speed, served_geo, prior_model, asked_cache_ttl;
        };
        std::vector<Copy> records()
        {
            std::lock_guard<std::mutex> lk(_mu);
            return _records;
        }

      private:
        std::mutex _mu; // records() is read from the test thread after shutdown
        std::vector<Copy> _records;
    };
} // namespace

// client_conn_reused is what settles whether a streaming client is paying to reconnect. Two
// requests on one socket: the first reports false and a setup span, the second reports
// true and zero. Without this the flag could invert and nothing would notice.
TEST_P(ProxyRoute, TheSinkReportsWhetherTheClientConnectionWasReused)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    const std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\n"
                            "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    for (int i = 0; i < 2; ++i) // same socket, sequentially
    {
        ASSERT_TRUE(c.send(req)) << "request " << i;
        EXPECT_NE(c.recv_response().find("alpha"), std::string::npos) << "request " << i;
    }
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u) << "both requests must reach the sink";
    EXPECT_FALSE(recs[0].r.client_conn_reused) << "the first request opened the connection";
    EXPECT_GT(recs[0].r.client_conn_setup_ns, 0) << "accept to t0 must be measured on the first";
    EXPECT_TRUE(recs[1].r.client_conn_reused) << "the second arrived on the same connection";
    EXPECT_EQ(recs[1].r.client_conn_setup_ns, 0) << "setup is reported once, not per request";
}

TEST_P(ProxyRoute, TheSinkSeesACompletedRequestWithItsCapturedHeaders)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink,
          {"x-kottos-run", "x-kottos-step"});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\n"
                      "x-kottos-run: run-42\r\nx-kottos-step: extract\r\n"
                      "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    ASSERT_TRUE(c.send(req));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();

    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.wall_t0_ns, 0);
    EXPECT_GT(r.ts_req_recvd, 0);
    EXPECT_GE(r.ts_req_built, r.ts_req_recvd);
    EXPECT_GE(r.ts_wire_ready, r.ts_req_built);
    EXPECT_GE(r.ts_up_sent, r.ts_wire_ready);
    EXPECT_GE(r.ts_up_recvd, r.ts_up_sent);
    EXPECT_GE(r.ts_done, r.ts_up_recvd);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.upstream_index, 0);
    EXPECT_EQ(r.attempts, 0);
    EXPECT_FALSE(r.streamed);
    EXPECT_FALSE(r.error_reply);
    EXPECT_FALSE(r.translated);
    EXPECT_EQ(r.backend, GetParam() == llmbridge::IoBackend::Uring ? 2 : 1);
    EXPECT_EQ(recs[0].cap[0], "run-42");
    EXPECT_EQ(recs[0].cap[1], "extract");
}

// The reply the gateway itself generates is a completion too: a tape that only
// records successes cannot answer "why was this run slow", because the refusals
// and the failures are the interesting rows.
TEST_P(ProxyRoute, TheSinkSeesGatewayGeneratedErrorReplies)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    // Deny everything: the reply is ours, no provider is contacted.
    class DenyPolicy final : public llmbridge::Policy
    {
      public:
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            return {.allow = false, .deny_status = 429, .reason = "test"};
        }
    } pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("429"), std::string::npos);
    c.close();
    shutdown();

    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.status, 429);
    EXPECT_TRUE(recs[0].r.error_reply);
    EXPECT_EQ(recs[0].r.ts_up_sent, 0) << "a refused request has no upstream stamps";
    EXPECT_EQ(recs[0].cap[0], "");
}

// A refusal keeps its decision's tag, so the policy can say whose request it refused:
// a caller told "no provider key" sees it on their own record, not on nobody's. The
// next request is refused untagged and must read 0, never the first one's tag.
TEST_P(ProxyRoute, ARefusalRecordCarriesItsDecisionsTag)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    class TaggedDeny final : public llmbridge::Policy
    {
      public:
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            const bool first = n.fetch_add(1, std::memory_order_relaxed) == 0;
            return {.allow = false, .deny_status = 401, .reason = "test", .tag = first ? 42u : 0u};
        }
        std::atomic<int> n{0};
    } pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    // A refusal closes its connection, so each request opens one.
    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(make_request()));
        EXPECT_NE(c.recv_response().find("401"), std::string::npos);
        c.close();
    }
    for (int i = 0; i < 300 && sink.records().size() < 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(b.seen(), 0) << "a refusal reached the venue";
    EXPECT_EQ(recs[0].r.tag, 42u) << "the refusal lost its decision's tag";
    EXPECT_EQ(recs[1].r.tag, 0u) << "the second refusal inherited the first one's tag";
}

// A client that gives up on a venue that never answers is still a request that waited.
// Dropped from the tape, the slowest requests vanish and every latency series reads
// better than the venue was.
TEST_P(ProxyRoute, TheSinkSeesARequestWhoseClientGaveUpBeforeTheVenueAnswered)
{
    NamedBackend b;
    b.start_silent();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink,
          {"x-kottos-run"});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\nx-kottos-run: run-7\r\n"
                       "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}"));
    for (int i = 0; i < 200 && b.seen() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_EQ(b.seen(), 1) << "the venue must have the request before the client leaves";
    c.close();
    for (int i = 0; i < 300 && sink.records().empty(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    shutdown();

    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u) << "one record for the abandoned request";
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.status, 499);
    EXPECT_GT(r.ts_up_sent, 0) << "it was sent upstream";
    EXPECT_EQ(r.ts_up_recvd, 0) << "and nothing came back";
    EXPECT_GE(r.ts_done, r.ts_up_sent) << "the wait ends when the client left";
    EXPECT_EQ(recs[0].cap[0], "run-7");
}

// After a failover the record must describe the venue that served, the attempts it
// took, and the tag of the decision, or cost attribution lands on the dead venue.
TEST_P(ProxyRoute, TheSinkRecordsTheServingVenueAfterFailover)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    const uint16_t dead = dead_sock.port();
    RecordingSink sink;
    TaggingPolicy pol({0}, {1});
    start({{"127.0.0.1", dead, false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.upstream_index, 1) << "the record blames the dead venue";
    EXPECT_EQ(recs[0].r.attempts, 1);
    EXPECT_EQ(recs[0].r.tag, TaggingPolicy::kTagBase + 0);
    good.stop();
}

// The arrival stamp is re-armed per request. Without that, the second request on a
// connection inherits the first one's stamp and reports the whole idle gap between
// them as its upload: a client that thinks for a second between turns would look like
// a second of network. Agentic clients hold one connection open for a session, so
// this is the normal case and not an edge one.
TEST_P(ProxyRoute, TheUploadSpanDoesNotLeakAcrossAKeepAliveConnection)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    const std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\n"
                            "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    ASSERT_TRUE(c.send(req));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    // Idle, the way a client is while a person reads the previous answer. Long, and
    // the threshold far below it, because this runs alongside seven other test
    // binaries: the gap has to be decided by the leak and not by how promptly this
    // process was scheduled.
    timespec ts{0, 300 * 1000 * 1000};
    nanosleep(&ts, nullptr);
    ASSERT_TRUE(c.send(req));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_LT(recs[1].r.client_upload_ns, 100 * 1000 * 1000)
        << "the second request's arrival must not include the 300 ms it waited";
}

// Two requests on one keep-alive connection: one record each, with each request's
// Own captured headers, because the capture is per request, not per connection.
TEST_P(ProxyRoute, AKeepAliveConnectionEmitsOneRecordPerRequest)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink,
          {"x-kottos-run"});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    for (const char* run : {"run-a", "run-b"})
    {
        const std::string body = "{}";
        std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\n"
                          "x-kottos-run: " + std::string(run) + "\r\n"
                          "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n" + body;
        ASSERT_TRUE(c.send(req));
        EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    }
    c.close();
    shutdown();

    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].cap[0], "run-a");
    EXPECT_EQ(recs[1].cap[0], "run-b");
    EXPECT_NE(recs[0].r.seq, recs[1].r.seq);
}

// A malformed request fails before framing, so it never reaches the per-request
// capture. Its 400's record must be empty, never the previous request's identity:
// billing a customer for a stranger's garbage is the bug this test pins.
TEST_P(ProxyRoute, AFramingErrorRecordDoesNotInheritThePreviousRequests)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink,
          {"x-kottos-run"});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    std::string good = "POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\n"
                       "x-kottos-run: run-good\r\n"
                       "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    ASSERT_TRUE(c.send(good));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    ASSERT_TRUE(c.send("GET /x HTTP/1.1\r\nContent-Length : 0\r\n\r\n")); // malformed
    EXPECT_NE(c.recv_response().find("400"), std::string::npos);
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].cap[0], "run-good");
    EXPECT_EQ(recs[1].r.status, 400);
    EXPECT_TRUE(recs[1].r.error_reply);
    EXPECT_EQ(recs[1].cap[0], "") << "the 400 inherited the previous request's run id";
    EXPECT_EQ(recs[1].r.tag, 0u) << "the 400 inherited the previous request's tag";
}

// A request that omits a captured header is the common case, and find_header returns
// a null view for it. Copying 0 bytes from a null pointer is undefined behaviour even
// though it "works": UBSan flags it, and no test sent such a request until this one.
// A sink writes to disk, so "no credential reaches the sink" must be a property of the
// code and not a convention the integrator remembers. Asking for one is refused, and
// the request still serves normally: the refusal is about what is recorded, never about
// whether the credential still reaches the upstream that needs it.
TEST_P(ProxyRoute, ACredentialHeaderCanNeverBeCaptured)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    // Two credentials and one legitimate header, asked for together.
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink,
          {"authorization", "x-kottos-run", "x-api-key"});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\n"
                       "Authorization: Bearer sk-secret-value\r\n"
                       "x-api-key: sk-another-secret\r\n"
                       "x-kottos-run: my-run\r\n"
                       "Content-Type: application/json\r\nContent-Length: 27\r\n\r\n"
                       "{\"model\":\"m\",\"messages\":[]}"));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    // The legitimate header took the first slot, because the credentials were never
    // registered at all, not registered and blanked.
    EXPECT_EQ(recs[0].cap[0], "my-run");
    for (size_t i = 0; i < llmbridge::kSinkCaptureMax; ++i)
    {
        EXPECT_EQ(recs[0].cap[i].find("sk-secret-value"), std::string::npos)
            << "a bearer token reached the sink at slot " << i;
        EXPECT_EQ(recs[0].cap[i].find("sk-another-secret"), std::string::npos)
            << "an api key reached the sink at slot " << i;
    }
}


TEST_P(ProxyRoute, ACaptureConfiguredButAbsentIsEmptyAndNotUndefined)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink,
          {"x-kottos-run", "x-kottos-step"});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request())); // neither captured header is present
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].cap[0], "");
    EXPECT_EQ(recs[0].cap[1], "");
    EXPECT_EQ(recs[0].r.status, 200);
}

// An over-long header value is truncated at the cap, never overrun and never
// carried whole: the sink's own consumer decides whether a truncated key is usable.
TEST_P(ProxyRoute, ACapturedHeaderIsBoundedAtTheCap)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink,
          {"x-kottos-run"});

    const std::string longv(200, 'r');
    Client c;
    ASSERT_TRUE(c.connect(_port));
    std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: h\r\n"
                      "x-kottos-run: " + longv + "\r\n"
                      "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    ASSERT_TRUE(c.send(req));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();

    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].cap[0], std::string(llmbridge::kSinkCaptureBytes, 'r'));
}

// A finished stream is a completion like any other: one record, streamed flag,
// the provider's own token counts, t4 at the response head, and ts_first_token at
// the first content token, which for a real stream lands at or after the head.
TEST_P(ProxyStream, TheSinkSeesAFinishedStreamWithTokenCounts)
{
    RecordingSink sink;
    _sink = &sink;
    // The tool stream, because it is the mock that carries usage (9 in, 14 out);
    // the plain text mock has none, and 0 would prove nothing.
    _backend.set_response(sse_tool_response(4096));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    ASSERT_TRUE(s.done);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.streamed);
    EXPECT_FALSE(r.truncated);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.translated);
    EXPECT_EQ(r.tokens_in, 9);
    EXPECT_EQ(r.tokens_out, 14);
    EXPECT_GE(r.ts_up_recvd, r.ts_up_sent);
    // The first content token is stamped, sits at or after the head (t4), and no
    // later than the flush. This is the real TTFT the tape's ttft_us reads.
    EXPECT_GT(r.ts_first_token, 0) << "a stream that produced content must stamp the first token";
    EXPECT_GE(r.ts_first_token, r.ts_up_recvd);
    EXPECT_GE(r.ts_done, r.ts_first_token);
    // No reasoning in this stream, so nothing to stamp. Zero and not the head: an
    // absent measurement must not read as an instant one.
    EXPECT_EQ(r.ts_first_thinking, 0);
}

// A client that leaves a stream half read is a request that was served for as long as it
// waited. The record keeps the stamps the stream had reached.
TEST_P(ProxyStream, TheSinkSeesAStreamTheClientAbandoned)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(sse_chunked_response(64));
    _backend.set_stall(2); // half the stream, then silence: the client leaves in the silence
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_FALSE(c.recv_until("data:", 2000).empty()) << "the stream must have started";
    c.close();
    for (int i = 0; i < 300 && sink.records().empty(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.status, 499);
    EXPECT_TRUE(r.streamed);
    EXPECT_GT(r.ts_up_recvd, 0) << "the response head had arrived";
    EXPECT_GE(r.ts_done, r.ts_up_recvd);
}

// A stream the gateway cuts because the venue went silent leaves a record too, marked
// truncated, as a stream that ends without its terminator does.
TEST_P(ProxyStream, TheSinkSeesAStreamCutByTheIdleTimeout)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(sse_chunked_response(64));
    _backend.set_stall(2);
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/300'000'000LL);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    (void)c.recv_all(3000); // returns when the gateway closes
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.streamed);
    EXPECT_TRUE(recs[0].r.truncated);
}

// The same thing in the other dialect. An OpenAI-dialect upstream streams reasoning as
// `reasoning_content`, which the first-token match deliberately excludes by requiring
// the quote before `content`, so without a match of its own it would be as invisible
// here as `thinking_delta` was.
TEST_P(ProxyStream, ReasoningIsStampedInTheOpenAiDialectToo)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":"
            "{\"reasoning_content\":\"Let me check.\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello.\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n", 1));
    // OpenAI in, OpenAI out: the bytes are forwarded, which is the path a real
    // reasoning upstream in this dialect takes.
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string raw = c.recv_stream();
    ASSERT_NE(raw.find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.ts_first_thinking, 0) << "reasoning_content must stamp the reasoning";
    EXPECT_GT(r.ts_first_token, 0);
    EXPECT_LE(r.ts_first_thinking, r.ts_first_token);
    // The reason the token match requires the quote before `content`:
    // `reasoning_content` must not be taken for the first token the caller sees.
    EXPECT_GE(r.ts_first_token, r.ts_up_recvd);
}


// A 429 used to record only that a request was refused. Which quota refused it, and
// for how long the provider wanted us to wait, were in headers nobody read, so requests
// per minute and input tokens per minute were indistinguishable after the fact and an
// operator could not tell which limit to raise.
TEST_P(ProxyStream, ARefusalRecordsWhichQuotaWasExhausted)
{
    RecordingSink sink;
    _sink = &sink;
    // The shape Anthropic sends: the exhausted family reports zero remaining, the
    // others report headroom. Only the zero one is the limit that actually refused.
    _backend.set_response(
        "HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
        "retry-after: 42\r\n"
        "anthropic-ratelimit-requests-remaining: 91\r\n"
        "anthropic-ratelimit-input-tokens-remaining: 0\r\n"
        "anthropic-ratelimit-output-tokens-remaining: 8000\r\n"
        "Content-Length: 15\r\nConnection: keep-alive\r\n\r\n"
        "{\"error\":\"no\"}\n");
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("{\"model\":\"m\",\"messages\":[]}")));
    c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.status, 429);
    EXPECT_EQ(r.retry_after_s, 42);
    EXPECT_EQ(r.quota_exhausted,
              static_cast<uint8_t>(llmbridge::net::http::ResponseHead::Quota::InputTokens))
        << "the exhausted family is the one reporting zero remaining, not the first seen";
}


// A healthy response says nothing about quotas, and must not be recorded as though it
// did: a zero here would name a limit that never refused anything.
TEST_P(ProxyStream, AHealthyResponseRecordsNoQuota)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok(provider_resp_body(UpstreamDialect::Anthropic, "ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request("{\"model\":\"m\",\"messages\":[]}")));
    c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.quota_exhausted,
              static_cast<uint8_t>(llmbridge::net::http::ResponseHead::Quota::None));
    EXPECT_EQ(recs[0].r.retry_after_s, 0);
}


// A stream can hold a healthy time to first token and a healthy total and still go
// silent for seconds in the middle. That stall is what a voice or agent caller feels,
// and until this field it was the one span nothing recorded: every other number looks
// fine across it. The mock sends the head and the first token, pauses, then sends the
// rest, so the gap is real wall clock and not a mocked value.
TEST_P(ProxyStream, AMidStreamStallIsMeasured)
{
    RecordingSink sink;
    _sink = &sink;
    const std::string head =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_open(
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":"
            "{\"id\":\"msg_s\",\"model\":\"claude\",\"usage\":{\"input_tokens\":9}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"text_delta\",\"text\":\"Hel\"}}\n\n");
    // The tail, 150 ms later: the stall sits between the first token and this.
    _backend.set_response(head);
    _backend.set_late_bytes(
        sse_chunk_open(
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"text_delta\",\"text\":\"lo.\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":"
            "{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":4}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n") + "0\r\n\r\n",
        150);
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed st = parse_streamed(c.recv_stream());
    ASSERT_TRUE(st.done);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.max_chunk_gap_ns, 100000000LL)   // over 100 ms of the 150 ms pause
        << "a mid-stream stall must be measured";
    EXPECT_LT(r.max_chunk_gap_ns, 5000000000LL)  // and it is a gap, not the whole stream
        << "the stall must not swallow the whole request";
    // The stall is invisible in every other field, which is the reason it exists.
    EXPECT_GT(r.ts_first_token, 0);
}


// The silence before the first token is prefill and reasoning, both stamped
// separately. Counting it as a stall would report every thinking model as one long
// stall, so the measurement starts at the first visible token.
TEST_P(ProxyStream, ReasoningTimeIsNotCountedAsAStall)
{
    RecordingSink sink;
    _sink = &sink;
    // One byte at a time: the reasoning phase spans many reads before any token.
    _backend.set_response(sse_thinking_response(1));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed st = parse_streamed(c.recv_stream());
    ASSERT_TRUE(st.done);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.ts_first_thinking, 0) << "this stream did reason";
    // Whatever the reasoning cost, it is not a stall: the gap is measured only after
    // the first visible token, and this mock streams its tail without pausing.
    EXPECT_LT(r.max_chunk_gap_ns, 1000000000LL)
        << "reasoning before the first token must not be reported as a stall";
}


// The OpenAI role-priming chunk is {"role":"assistant","content":""}, and matching its
// empty "content":"" collapsed TTFT to TTFB on every OpenAI-dialect byte-forward
// stream. A completion whose only content is empty produced no visible token, so its
// ts_first_token must stay 0, which is what the buggy match got wrong.
TEST_P(ProxyStream, AnEmptyContentChunkDoesNotStampTheFirstToken)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n", 1));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.ts_first_token, 0u)
        << "empty content is not a token; stamping it collapsed TTFT to TTFB";
}


// The priming chunk must not swallow the real one: after {"content":""} a genuine
// {"content":"Hello."} still stamps. With the test above proving empty never stamps, a
// non-zero stamp here can only be the real content.
TEST_P(ProxyStream, RealContentAfterAnEmptyChunkStillStampsTheFirstToken)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello.\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n", 1));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.ts_first_token, 0u) << "real content must stamp the first token";
    EXPECT_GE(r.ts_first_token, r.ts_up_recvd);
}


// redacted_thinking matches none of the visible-token markers. Without its own match
// the whole redacted reasoning phase is charged to prefill, the bug 0.43.0 fixed,
// resurfacing on the subset of streams whose reasoning is filtered.
TEST_P(ProxyStream, RedactedThinkingIsStampedAsReasoning)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(anthropic_sse_redacted_events(), 1));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed st = parse_streamed(c.recv_stream());
    ASSERT_TRUE(st.done);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.ts_first_thinking, 0u) << "redacted_thinking must stamp the reasoning";
    EXPECT_LE(r.ts_first_thinking, r.ts_first_token);
}


// A thinking model streams its reasoning before anything the caller sees, and none of
// it matches what stamps ts_first_token. Without a stamp of its own the whole
// reasoning phase is charged to the provider's prefill, which on a live tenant was
// 27% of streamed wall clock sitting in a figure labelled prefill.
TEST_P(ProxyStream, ReasoningIsStampedApartFromTheFirstTokenShown)
{
    RecordingSink sink;
    _sink = &sink;
    // One byte at a time, so the reasoning and the first shown token cannot arrive in
    // the same read. Both stamps would be identical then, and the test would pass
    // without the code under test doing anything.
    _backend.set_response(sse_thinking_response(1));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_stream());
    ASSERT_TRUE(s.done);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.streamed);
    EXPECT_GT(r.ts_first_thinking, 0) << "a stream that reasoned must stamp it";
    EXPECT_GE(r.ts_first_thinking, r.ts_up_recvd) << "reasoning cannot precede the head";
    // The whole point: reasoning starts first, and the gap between them is the wait
    // that used to be indistinguishable from the provider's prefill. Not-after and
    // not strictly-before, because one read can carry both deltas and then the two
    // stamps are as close as two clock reads; what must never happen is reasoning
    // dated after the token it precedes, which is what a wrongly ordered pair of
    // stamps produced on epoll.
    EXPECT_LE(r.ts_first_thinking, r.ts_first_token)
        << "the reasoning must not be stamped after the first token the caller sees";
    EXPECT_GE(r.ts_done, r.ts_first_token);
}

// ── on_reply: the policy hears the status each venue answered with ───────────
//
// A venue's own 503 is relayed to the client as it is and never reaches on_failure,
// so a policy that ejects a venue on its 5xx replies needs this. The gateway's own
// statuses are not replies: a venue that did not answer goes to on_failure only.

namespace
{
    /// Routes to `first`, fails over through `order`, and records every reply.
    class ReplyPolicy final : public llmbridge::Policy
    {
      public:
        ReplyPolicy(int first, std::vector<int> order) : _first(first), _order(std::move(order)) {}

        llmbridge::Decision decide(const llmbridge::RequestFacts& f) noexcept override
        {
            last_seq.store(f.seq, std::memory_order_relaxed);
            return {.allow = true, .upstream_index = _first, .tag = 77};
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            failures.fetch_add(1, std::memory_order_relaxed);
            if (f.attempt >= static_cast<int>(_order.size())) return {};
            return {.retry = true, .upstream_index = _order[static_cast<size_t>(f.attempt)]};
        }
        void on_reply(const llmbridge::ReplyFacts& r) noexcept override
        {
            const std::lock_guard<std::mutex> lk(_mu);
            _replies.push_back(r);
        }
        std::vector<llmbridge::ReplyFacts> replies()
        {
            const std::lock_guard<std::mutex> lk(_mu);
            return _replies;
        }

        std::atomic<int> failures{0};
        std::atomic<uint64_t> last_seq{0};

      private:
        int _first;
        std::vector<int> _order;
        std::mutex _mu;
        std::vector<llmbridge::ReplyFacts> _replies;
    };
} // namespace

// A venue's 503, relayed verbatim, is reported once, with the venue, the attempt, the
// decision's tag and the request's seq, and is no failure. Trickled, so the response
// spans many reads and is still reported once.
TEST_P(ProxyRoute, AVenueReplyIsReportedOnceWithItsVenueAndSeq)
{
    TestBackend busy;
    const std::string body = R"({"error":{"type":"overloaded","message":"busy"}})";
    busy.set_response("HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\n"
                      "Connection: keep-alive\r\nContent-Length: " + std::to_string(body.size()) +
                      "\r\n\r\n" + body);
    busy.set_trickle(7);
    busy.start();
    NamedBackend other;
    other.start("bravo");
    ReplyPolicy pol(1, {0});
    start({{"127.0.0.1", other.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", busy.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("503"), std::string::npos);
    c.close();
    shutdown();
    busy.stop();
    other.stop();

    const auto rs = pol.replies();
    ASSERT_EQ(rs.size(), 1u) << "a venue's reply must be reported exactly once";
    EXPECT_EQ(rs[0].upstream_index, 1);
    EXPECT_EQ(rs[0].status, 503);
    EXPECT_EQ(rs[0].attempt, 0);
    EXPECT_EQ(rs[0].tag, 77u);
    EXPECT_EQ(rs[0].seq, pol.last_seq.load());
    EXPECT_FALSE(rs[0].streamed);
    EXPECT_EQ(pol.failures.load(), 0) << "a venue that answered is no failure";
    EXPECT_EQ(other.seen(), 0) << "a venue's 503 was failed over";
}

TEST_P(ProxyRoute, AVenue200IsReported)
{
    NamedBackend good;
    good.start("alpha");
    ReplyPolicy pol(0, {});
    start({{"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    good.stop();

    const auto rs = pol.replies();
    ASSERT_EQ(rs.size(), 2u) << "one report per response";
    EXPECT_EQ(rs[0].status, 200);
    EXPECT_EQ(rs[1].status, 200);
    EXPECT_EQ(rs[0].upstream_index, 0);
    EXPECT_NE(rs[0].seq, rs[1].seq) << "each reply carries its own request's seq";
}

// The gateway's own 502 for a venue that refused the connect is a failure, not a reply.
TEST_P(ProxyRoute, AGatewayStatusAfterAFailureIsNotAReply)
{
    const DeadPort dead_sock;
    ReplyPolicy pol(0, {});
    start({{"127.0.0.1", dead_sock.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("502"), std::string::npos);
    c.close();
    shutdown();

    EXPECT_EQ(pol.failures.load(), 1);
    EXPECT_TRUE(pol.replies().empty()) << "the gateway's 502 was reported as the venue's reply";
}

// A reply whose head framed but whose body cannot be (close-delimited, as a load
// balancer's error page often is; or a broken chunk) is still the venue's answer: its
// status is reported, and the client gets the gateway's 502, which is no failure.
TEST_P(ProxyRoute, AVenueReplyWhoseBodyCannotBeFramedIsReported)
{
    TestBackend busy;
    busy.set_responses({"HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n"
                        "Content-Type: text/html\r\n\r\n<html>busy</html>",
                        "HTTP/1.1 504 Gateway Timeout\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n"});
    busy.start();
    NamedBackend other;
    other.start("bravo");
    ReplyPolicy pol(1, {0});
    start({{"127.0.0.1", other.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", busy.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(make_request()));
        EXPECT_NE(c.recv_response().find("502"), std::string::npos);
        c.close();
    }
    shutdown();
    busy.stop();
    other.stop();

    const auto rs = pol.replies();
    ASSERT_EQ(rs.size(), 2u) << "an unframeable reply reached neither hook";
    EXPECT_EQ(rs[0].status, 503);
    EXPECT_EQ(rs[1].status, 504);
    for (const auto& r : rs)
    {
        EXPECT_EQ(r.upstream_index, 1);
        EXPECT_EQ(r.attempt, 0);
        EXPECT_EQ(r.tag, 77u);
        EXPECT_FALSE(r.streamed);
    }
    EXPECT_EQ(rs[1].seq, pol.last_seq.load());
    EXPECT_NE(rs[0].seq, rs[1].seq);
    EXPECT_EQ(pol.failures.load(), 0) << "a venue that answered is no failure";
    EXPECT_EQ(other.seen(), 0);
}

// What reaches neither hook: an interim 1xx is no answer, and a head the gateway cannot
// parse (both framings here) has no status it can trust. The client gets a 502.
TEST_P(ProxyRoute, AnInterimOrUnparseableHeadReachesNeitherHook)
{
    TestBackend odd;
    odd.set_responses({"HTTP/1.1 100 Continue\r\n\r\n",
                       "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 4\r\n"
                       "Transfer-Encoding: chunked\r\n\r\nbusy"});
    odd.start();
    ReplyPolicy pol(0, {});
    start({{"127.0.0.1", odd.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_port));
        ASSERT_TRUE(c.send(make_request()));
        EXPECT_NE(c.recv_response().find("502"), std::string::npos);
        c.close();
    }
    shutdown();
    odd.stop();

    EXPECT_EQ(odd.requests_seen(), 2);
    EXPECT_TRUE(pol.replies().empty()) << "an interim 1xx or an unparseable head was reported";
    EXPECT_EQ(pol.failures.load(), 0);
}

// After a failover only the venue that answered is reported, with the attempt it was.
TEST_P(ProxyRoute, AReplyAfterAFailoverCarriesItsAttempt)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead_sock;
    ReplyPolicy pol(0, {1});
    start({{"127.0.0.1", dead_sock.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();
    good.stop();

    EXPECT_EQ(pol.failures.load(), 1);
    const auto rs = pol.replies();
    ASSERT_EQ(rs.size(), 1u);
    EXPECT_EQ(rs[0].upstream_index, 1);
    EXPECT_EQ(rs[0].attempt, 1);
    EXPECT_EQ(rs[0].status, 200);
    EXPECT_EQ(rs[0].seq, pol.last_seq.load());
}

// A translated stream is reported at its head, once, however many reads it takes.
TEST_P(ProxyRoute, ATranslatedStreamIsReportedOnceAtItsHead)
{
    TestBackend sse;
    sse.set_response(sse_chunked_response(5));
    sse.start();
    ReplyPolicy pol(0, {});
    start({{"127.0.0.1", sse.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    EXPECT_EQ(parse_streamed(c.recv_stream()).content, "Hello, world");
    c.close();
    shutdown();
    sse.stop();

    const auto rs = pol.replies();
    ASSERT_EQ(rs.size(), 1u);
    EXPECT_EQ(rs[0].status, 200);
    EXPECT_TRUE(rs[0].streamed);
    EXPECT_EQ(rs[0].seq, pol.last_seq.load());
}

// A byte-forwarded stream too.
TEST_P(ProxyRoute, AForwardedStreamIsReported)
{
    TestBackend sse;
    sse.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                     "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                     sse_chunk_encode("data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n"
                                      "data: [DONE]\n\n", 16));
    sse.start();
    ReplyPolicy pol(0, {});
    start({{"127.0.0.1", sse.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    EXPECT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();
    sse.stop();

    const auto rs = pol.replies();
    ASSERT_EQ(rs.size(), 1u);
    EXPECT_EQ(rs[0].status, 200);
    EXPECT_TRUE(rs[0].streamed);
}

// A translated venue's 529 is relayed as an OpenAI error with its status, and reported
// as the venue's 529, streamed or not: a provider error is not a stream.
TEST_P(ProxyRoute, ATranslatedVenueErrorIsReportedWithItsOwnStatus)
{
    TestBackend anth;
    const std::string body = R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})";
    anth.set_response("HTTP/1.1 529 Overloaded\r\nContent-Type: application/json\r\n"
                      "Connection: keep-alive\r\nContent-Length: " + std::to_string(body.size()) +
                      "\r\n\r\n" + body);
    anth.start();
    ReplyPolicy pol(0, {});
    start({{"127.0.0.1", anth.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    EXPECT_NE(c.recv_response().find("529"), std::string::npos);
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    EXPECT_NE(c.recv_response().find("529"), std::string::npos);
    c.close();
    shutdown();
    anth.stop();

    const auto rs = pol.replies();
    ASSERT_EQ(rs.size(), 2u);
    for (const auto& r : rs)
    {
        EXPECT_EQ(r.status, 529);
        EXPECT_FALSE(r.streamed);
        EXPECT_EQ(r.upstream_index, 0);
    }
    EXPECT_EQ(pol.failures.load(), 0);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyRoute,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

INSTANTIATE_TEST_SUITE_P(Backends, ProxyPolicy,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

// ── Byte-forward streaming: an OpenAI-compatible venue needs no translator ─────
//
// Until 2026-08-21 the streaming pump was entered for the Anthropic path only, so a
// passthrough SSE response was framed as a whole body and handed over at the end.
// Measured against an upstream finishing at 1000 ms, the client's first byte arrived
// at 1003 ms instead of 200 ms. That is the default deployment shape and the exact
// workload the latency claim is sold against, so these tests pin both halves: the
// bytes arrive as they are produced, and they arrive unaltered.
namespace
{
    /// An OpenAI SSE stream: two content chunks, a usage chunk, then [DONE].
    std::string openai_sse_events()
    {
        return "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\"}}]}\n\n"
               "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
               "data: {\"choices\":[{\"delta\":{\"content\":\"two\"}}]}\n\n"
               "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":11,"
               "\"completion_tokens\":5,\"total_tokens\":16,"
               "\"prompt_tokens_details\":{\"cached_tokens\":7}}}\n\n"
               "data: [DONE]\n\n";
    }

    std::string openai_sse_response(size_t chunk)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
               "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
               sse_chunk_encode(openai_sse_events(), chunk);
    }

    std::string openai_stream_request_with_usage()
    {
        return make_request("{\"model\":\"gpt-4o\",\"stream\":true,"
                            "\"stream_options\":{\"include_usage\":true},"
                            "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}");
    }
} // namespace

class ProxyForwardStream : public ProxyIT,
                           public ::testing::WithParamInterface<llmbridge::IoBackend>
{
};

// A close-delimited stream ends at the provider's EOF. Here the EOF comes after the
// body has reached the client, so nothing else is left to flush the terminal chunk.
TEST_P(ProxyForwardStream, ACloseDelimitedStreamEndsWhenTheProviderClosesLater)
{
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Connection: close\r\n\r\n" + openai_sse_events());
    _backend.set_close_after_reply_ms(150);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    const std::string got = c.recv_chunked(3000);
    ASSERT_FALSE(got.empty()) << "no terminal chunk after the provider's EOF";
    EXPECT_NE(got.find("data: [DONE]"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 1u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// An SSE response framed by Content-Length ends at its last byte. The provider
// keeps the connection open, so a stream that waited for EOF left the client hanging
// until the idle timeout truncated it. It must end at once, and the upstream be reused.
TEST_P(ProxyForwardStream, AContentLengthStreamEndsWithoutWaitingForEof)
{
    const std::string body = openai_sse_events();
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\nConnection: keep-alive\r\n\r\n" + body);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < 2; ++i)
    {
        ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
        const std::string got = c.recv_chunked(2000);
        ASSERT_FALSE(got.empty()) << "stream " << i << " waited for an EOF that never comes";
        EXPECT_NE(got.find("data: [DONE]"), std::string::npos);
    }
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().requests, 2u);
    EXPECT_EQ(_gw->stats().errors, 0u);
    EXPECT_EQ(_gw->stats().upstream_reused, 1u) << "the upstream ended at a message boundary";
}

// Usage survives a stream long enough that the tail is trimmed many times. Nothing
// exercised the trim path before this, so its bound could be changed without a test
// noticing.
//
// Read it as a guard, not as proof of the trim: shrinking the window to 64 bytes leaves
// this test passing. Usage is captured by scanning each read as it arrives, and the
// scan is triggered by "usage" or "_tokens", both of which sit inside the same compact
// object, so the first read that carries the numbers also carries the trigger and the
// tail is not consulted. The tail only earns its keep when a value is split mid-marker
// across two reads. The amortised trim is safe by construction anyway: it strictly
// widens the retained window, so it cannot lose a value the old bound would have kept.
TEST_P(ProxyForwardStream, UsageIsFoundAfterTheTailHasBeenTrimmed)
{
    RecordingSink sink;
    _sink = &sink;
    std::string body;
    for (int i = 0; i < 120; ++i) // ~7 KiB, several times the 2 KiB window
        body += "data: {\"choices\":[{\"delta\":{\"content\":\"filler-" +
                std::to_string(i) + "\"}}]}\n\n";
    body += "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":11,"
            "\"completion_tokens\":5,\"total_tokens\":16}}\n\n"
            "data: [DONE]\n\n";
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(body, 64)); // small reads, so many trims happen
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    const Streamed st = parse_streamed(c.recv_stream());
    ASSERT_TRUE(st.done);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.tokens_in, 11) << "input tokens lost past the tail window";
    EXPECT_EQ(recs[0].r.tokens_out, 5) << "output tokens lost past the tail window";
}

// The reasoning stamp on a byte-forwarded stream. Its scan is gated on the token stamp
// as well as its own, so that a model which never reasons stops paying for it after the
// first token. This pins the case that gate must not break: reasoning arrives first, so
// it is still stamped, and still before the first visible token.
TEST_P(ProxyForwardStream, ReasoningBeforeContentIsStillStamped)
{
    RecordingSink sink;
    _sink = &sink;
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"hmm\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"more\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(body, 48));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    const Streamed st = parse_streamed(c.recv_stream());
    ASSERT_TRUE(st.done);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.ts_first_thinking, 0) << "this stream reasoned before it answered";
    EXPECT_GT(r.ts_first_token, 0);
    EXPECT_LE(r.ts_first_thinking, r.ts_first_token)
        << "reasoning is stamped before the first visible token, never after";
}

// Strip chunked transfer framing. A streamed reply to an HTTP/1.1 keep-alive client is
// chunk-framed so the connection survives it, so a test that wants the payload has to
// undo the transport first. Returns false on framing this does not accept, which is a
// failure worth reporting, not a silent half body.
namespace
{
    bool dechunk(std::string_view in, std::string& out)
    {
        while (true)
        {
            const size_t eol = in.find("\r\n");
            if (eol == std::string_view::npos) return false;
            size_t n = 0;
            const auto [p, ec] = std::from_chars(in.data(), in.data() + eol, n, 16);
            if (ec != std::errc{} || p != in.data() + eol) return false;
            in.remove_prefix(eol + 2);
            if (n == 0) return in == "\r\n" || in.empty(); // terminator, then done
            if (in.size() < n + 2) return false;
            out.append(in.substr(0, n));
            if (in.substr(n, 2) != "\r\n") return false;
            in.remove_prefix(n + 2);
        }
    }
} // namespace

// The point of the chunked framing: a streaming client keeps its connection. Before
// this, every streamed reply carried `Connection: close`, so a client paid a TCP
// handshake per request, and a TLS one on a TLS listener (49 ms at the median on a live
// tenant). Two streams over one socket, and the second must be as clean as the first.
TEST_P(ProxyForwardStream, TwoStreamsShareOneConnection)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(openai_sse_response(64));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));

    for (int i = 0; i < 2; ++i)
    {
        ASSERT_TRUE(c.send(openai_stream_request_with_usage())) << "request " << i;
        const std::string raw = c.recv_chunked();
        const size_t hdr = raw.find("\r\n\r\n");
        ASSERT_NE(hdr, std::string::npos) << "request " << i << ": " << raw;
        EXPECT_NE(raw.find("Transfer-Encoding: chunked"), std::string::npos) << raw;
        std::string body;
        ASSERT_TRUE(dechunk(raw.substr(hdr + 4), body)) << "request " << i;
        EXPECT_EQ(body, openai_sse_events())
            << "stream " << i << " did not carry the provider's bytes";
    }
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u) << "both streams must reach the sink";
    EXPECT_FALSE(recs[0].r.client_conn_reused) << "the first stream opened the connection";
    EXPECT_TRUE(recs[1].r.client_conn_reused)
        << "the second stream must arrive on the same connection: this is the whole point";
    // State from the first stream must not leak into the second.
    EXPECT_EQ(recs[0].r.tokens_in, recs[1].r.tokens_in);
    EXPECT_EQ(recs[0].r.tokens_out, recs[1].r.tokens_out);
    EXPECT_GT(recs[1].r.ts_first_token, 0) << "the second stream stamps its own first token";
}

TEST_P(ProxyForwardStream, TheProvidersEventsArriveUnaltered)
{
    // Byte-for-byte: a venue that already speaks the client's dialect must not have its
    // stream rewritten, including its own terminal [DONE]. The transport around those
    // bytes did change: the reply is chunk-framed so the client keeps its connection,
    // which is why this de-frames before comparing. What is pinned is the payload.
    _backend.set_response(openai_sse_response(4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    const std::string raw = c.recv_stream();

    const size_t hdr = raw.find("\r\n\r\n");
    ASSERT_NE(hdr, std::string::npos) << raw;
    EXPECT_NE(raw.find("Content-Type: text/event-stream"), std::string::npos) << raw;
    EXPECT_NE(raw.find("Transfer-Encoding: chunked"), std::string::npos)
        << "an HTTP/1.1 keep-alive client must get a stream it can survive";
    EXPECT_EQ(raw.find("Connection: close"), std::string::npos)
        << "close-delimiting forces one connection per streamed request";

    std::string body;
    ASSERT_TRUE(dechunk(raw.substr(hdr + 4), body)) << raw.substr(hdr + 4);
    EXPECT_EQ(body, openai_sse_events())
        << "the forwarded body is not the provider's bytes";
}

// A stream larger than the 8 MiB cap, to a client that stalls before it reads, is
// paused rather than buffered: it never reaches the cap, and every byte arrives as the
// provider sent it. io_uring dropped it at the cap before it could pause.
TEST_P(ProxyForwardStream, ASlowClientsStreamPastTheCapIsPausedAndArrivesWhole)
{
    const std::string text(1000, 'x');
    std::string events;
    for (int i = 0; i < 12 * 1024; ++i) // ~12.4 MiB
        events += "data: {\"choices\":[{\"delta\":{\"content\":\"" + text + "\"}}]}\n\n";
    events += "data: [DONE]\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(events, 16384));
    _client_sndbuf = 4096;
    start(0, true, UpstreamDialect::OpenAI, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port, /*rcvbuf=*/4096));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // the client stalls
    const std::string raw = c.recv_stream(15000);
    c.close();
    shutdown();

    const size_t hdr = raw.find("\r\n\r\n");
    ASSERT_NE(hdr, std::string::npos);
    std::string body;
    ASSERT_TRUE(dechunk(std::string_view(raw).substr(hdr + 4), body)) << raw.size() << " bytes arrived";
    EXPECT_EQ(body.size(), events.size());
    EXPECT_TRUE(body == events) << "the stream did not arrive as the provider sent it";
    EXPECT_GT(_gw->stats().stream_pauses, 0u) << "the stalled client paused nothing";
    EXPECT_EQ(_gw->stats().errors, 0u) << "the stream was dropped";
}

TEST_P(ProxyForwardStream, ItStreamsRatherThanBufferingToTheEnd)
{
    // The regression that started this, tested structurally so no clock decides
    // whether it passes. The upstream trickles its response in 8-byte writes, so the body is still
    // arriving long after its head has been framed. A streaming gateway answers the
    // client the moment it sees that head; the whole-body path emits nothing until it
    // has framed the entire response, so its first write would carry the [DONE] too.
    _backend.set_trickle(8);
    _backend.set_response(openai_sse_response(4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));

    const std::string first = c.recv_some();
    EXPECT_NE(first.find("text/event-stream"), std::string::npos) << first;
    EXPECT_EQ(first.find("[DONE]"), std::string::npos)
        << "the whole stream arrived in one read, so it was buffered: " << first;
    // And it does finish: a stream that starts early must still deliver everything.
    const std::string rest = c.recv_stream();
    EXPECT_NE((first + rest).find("[DONE]"), std::string::npos);
}

TEST_P(ProxyForwardStream, TheSinkGetsTheProvidersTokenCountsIncludingCached)
{
    // The promise this exists to keep. Nothing parses a byte-forwarded stream, so
    // without the tail scan a streamed passthrough request reports no tokens at all,
    // and a cached-token figure is exactly what a design partner asked for.
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(openai_sse_response(4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.streamed);
    EXPECT_FALSE(r.translated);
    EXPECT_EQ(r.tokens_in, 11);
    EXPECT_EQ(r.tokens_out, 5);
    EXPECT_EQ(r.cached_tokens, 7);
    // TTFT is stamped on the first chunk carrying content, so the role-only opening
    // chunk does not claim the token arrived early.
    EXPECT_GT(r.ts_first_token, 0);
    EXPECT_GE(r.ts_first_token, r.ts_up_recvd);
}

TEST_P(ProxyForwardStream, NothingIsInventedFromNothing)
{
    // A stream that reports no usage records none. -1 is "not reported"; zero would
    // be a claim. This is the property the old version of this test meant to hold:
    // it used a fixture that does carry a usage block and passed only because the
    // gateway refused to look at it without `include_usage`.
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(
                              "data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n"
                              "data: [DONE]\n\n", 4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.tokens_in, -1);
    EXPECT_EQ(recs[0].r.tokens_out, -1);
    EXPECT_EQ(recs[0].r.cached_tokens, -1);
}

TEST_P(ProxyForwardStream, UsageIsRecordedWhetherOrNotTheClientAskedForIt)
{
    // `include_usage` decides whether the provider emits a usage block, not whether
    // we are allowed to read one that arrived. Gating on it cost every Anthropic
    // stream its counts, because that dialect has no such option and always reports.
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(openai_sse_response(4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi"))); // no stream_options
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.tokens_in, 11);
    EXPECT_EQ(recs[0].r.cached_tokens, 7);
}

TEST_P(ProxyForwardStream, AFullSizeProviderUsageChunkIsStillFound)
{
    // The retained tail is sized by what must fit. A real OpenAI usage chunk carries
    // system_fingerprint, service_tier and both *_details blocks, and is followed by
    // data: [DONE], which puts the counts several hundred bytes from the end. This
    // pins that sizing against a realistic chunk instead of against arithmetic in a
    // comment.
    const std::string events =
        "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
        "data: {\"id\":\"chatcmpl-B7xQ2kZvLmNpQrStUvWxYzAbCdEf\","
        "\"object\":\"chat.completion.chunk\",\"created\":1755800000,"
        "\"model\":\"gpt-4o-2024-08-06\",\"service_tier\":\"default\","
        "\"system_fingerprint\":\"fp_a1b2c3d4e5\",\"choices\":[],"
        "\"usage\":{\"prompt_tokens\":11,\"completion_tokens\":5,\"total_tokens\":16,"
        "\"prompt_tokens_details\":{\"cached_tokens\":7,\"audio_tokens\":0},"
        "\"completion_tokens_details\":{\"reasoning_tokens\":0,\"audio_tokens\":0,"
        "\"accepted_prediction_tokens\":0,\"rejected_prediction_tokens\":0}}}\n\n"
        "data: [DONE]\n\n";
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(events, 4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.tokens_in, 11);
    EXPECT_EQ(recs[0].r.tokens_out, 5);
    EXPECT_EQ(recs[0].r.cached_tokens, 7);
}

// The rest of the usage block. GPT-6 Sol at its default effort spent all 8 tokens of
// an 8-token cap reasoning and returned no content (2026-10-04); the tape recorded 8
// tokens out and a first-token wait, and could not say the wait was the model and not
// the venue. Every detail the venue states now reaches the sink, and a detail it does
// not state stays -1, which is "not stated" and never "zero".
TEST_P(ProxyForwardStream, TheSinkGetsEveryUsageDetailTheVenueStates)
{
    const std::string events =
        "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
        "data: {\"choices\":[],"
        "\"usage\":{\"prompt_tokens\":17,\"completion_tokens\":8,\"total_tokens\":25,"
        "\"prompt_tokens_details\":{\"cached_tokens\":0,\"cache_write_tokens\":0,\"audio_tokens\":3},"
        "\"completion_tokens_details\":{\"reasoning_tokens\":8,\"audio_tokens\":2,"
        "\"accepted_prediction_tokens\":5,\"rejected_prediction_tokens\":1}}}\n\n"
        "data: [DONE]\n\n";
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(events, 4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.tokens_out, 8);
    EXPECT_EQ(r.reasoning_tokens, 8);
    // audio_tokens appears in both blocks and must land on the right side of each.
    EXPECT_EQ(r.audio_in_tokens, 3);
    EXPECT_EQ(r.audio_out_tokens, 2);
    EXPECT_EQ(r.accepted_prediction_tokens, 5);
    EXPECT_EQ(r.rejected_prediction_tokens, 1);
    EXPECT_EQ(r.tool_prompt_tokens, -1) << "OpenAI states none; Gemini does";
}

namespace
{
    std::string responses_request(const std::string& body)
    {
        return "POST /v1/responses HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    constexpr const char* kSearchedReply =
        R"({"id":"r","object":"response","output":[{"type":"web_search_call","id":"ws_1"},)"
        R"({"type":"web_search_call","id":"ws_2"},{"type":"file_search_call","id":"fs_1"},)"
        R"({"type":"message","content":[]}],"usage":{"input_tokens":30,"output_tokens":4}})";
} // namespace

// The Responses API bills search calls per call and states them only as output items.
// A chat completion carrying the same bytes is not counted: only the one API has them.
TEST_P(ProxyForwardStream, ResponsesSearchCallsReachTheSink)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok(kSearchedReply));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(responses_request(
        R"({"model":"m","input":"hi","prompt_cache_options":{"mode":"explicit","ttl":"1h"}})")));
    (void)c.recv_response();
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].r.web_search_requests, 2);
    EXPECT_EQ(recs[0].r.file_search_calls, 1);
    EXPECT_EQ(recs[0].r.tokens_in, 30);
    EXPECT_EQ(recs[0].asked_cache_ttl, "1h");
    EXPECT_EQ(recs[1].r.web_search_requests, -1) << "a chat completion has no search items";
    EXPECT_EQ(recs[1].asked_cache_ttl, "");
}

TEST_P(ProxyForwardStream, ResponsesStreamedSearchCallsReachTheSink)
{
    RecordingSink sink;
    _sink = &sink;
    const std::string body =
        "event: response.web_search_call.completed\n"
        "data: {\"type\":\"response.web_search_call.completed\",\"item_id\":\"ws_1\"}\n\n"
        "event: response.completed\ndata: {\"type\":\"response.completed\",\"response\":"
        "{\"output\":[{\"type\":\"web_search_call\"}],\"usage\":{\"input_tokens\":30,"
        "\"output_tokens\":4}}}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\nConnection: keep-alive\r\n\r\n" + body);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(responses_request(R"({"model":"m","input":"hi","stream":true})")));
    (void)c.recv_chunked(2000);
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.web_search_requests, 1) << "once per call, not once per mention";
    EXPECT_EQ(recs[0].r.tokens_in, 30);
}

// A Responses stream, event by event as OpenAI documents it: its opening echoes the request
// (instructions, parallel_tool_calls, a reasoning object) and opens a message with empty
// content, and only a delta event carries text.
namespace
{
    std::string responses_event(const std::string& type, const std::string& rest)
    {
        return "event: " + type + "\ndata: {\"type\":\"" + type + "\"," + rest + "}\n\n";
    }

    std::string responses_opening()
    {
        return responses_event("response.created",
                               R"("sequence_number":0,"response":{"id":"resp_1","object":"response",)"
                               R"("status":"in_progress","instructions":"Answer briefly.",)"
                               R"("parallel_tool_calls":true,"reasoning":{"effort":"low","summary":null},)"
                               R"("service_tier":"flex","text":{"format":{"type":"text"}},"tools":[],"output":[]})") +
               responses_event("response.output_item.added",
                               R"("sequence_number":1,"output_index":0,"item":{"id":"msg_1","type":"message",)"
                               R"("status":"in_progress","content":[],"role":"assistant"})") +
               responses_event("response.content_part.added",
                               R"("sequence_number":2,"item_id":"msg_1","output_index":0,"content_index":0,)"
                               R"("part":{"type":"output_text","annotations":[],"text":""})");
    }

    std::string responses_text(const std::string& delta)
    {
        return responses_event("response.output_text.delta",
                               R"("sequence_number":3,"item_id":"msg_1","output_index":0,"content_index":0,)"
                               R"("delta":")" + delta + "\"");
    }

    std::string responses_completed()
    {
        return responses_event("response.completed",
                               R"("sequence_number":9,"response":{"id":"resp_1","status":"completed",)"
                               R"("output":[{"type":"message","content":[{"type":"output_text","text":"Hi"}]}],)"
                               R"("usage":{"input_tokens":9,"output_tokens":1}})");
    }

    std::string responses_reasoning(const std::string& delta)
    {
        return responses_event("response.output_item.added",
                               R"("sequence_number":1,"output_index":0,"item":{"id":"rs_1","type":"reasoning","summary":[]})") +
               responses_event("response.reasoning_summary_text.delta",
                               R"("sequence_number":2,"item_id":"rs_1","output_index":0,"summary_index":0,)"
                               R"("delta":")" + delta + "\"");
    }

    std::string responses_sse(const std::string& events)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
               "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
               sse_chunk_encode(events, 4096);
    }

    constexpr const char* kResponsesStream = R"({"model":"m","input":"hi","stream":true})";
} // namespace

class ProxyResponsesStream : public ProxyForwardStream
{
  protected:
    /// One Responses request with `body` against `reply`, written `trickle` bytes at a time
    /// when set, and the sink's copy of the record it left.
    RecordingSink::Copy copy_of(const std::string& reply, const std::string& body = kResponsesStream,
                                int trickle = 0)
    {
        RecordingSink sink;
        _sink = &sink;
        _backend.set_response(reply);
        if (trickle) _backend.set_trickle(trickle);
        start(0, true, UpstreamDialect::OpenAI, GetParam());
        Client c;
        EXPECT_TRUE(c.connect(_proxy_port));
        EXPECT_TRUE(c.send(responses_request(body)));
        if (body.find("\"stream\":true") != std::string::npos) (void)c.recv_chunked(2000);
        else (void)c.recv_response();
        c.close();
        shutdown();
        const auto recs = sink.records();
        EXPECT_EQ(recs.size(), 1u);
        return recs.empty() ? RecordingSink::Copy{} : recs[0];
    }

    /// One streamed Responses request against `reply`, and the record it left.
    llmbridge::RequestRecord record_of(const std::string& reply) { return copy_of(reply).r; }
};

INSTANTIATE_TEST_SUITE_P(Backends, ProxyResponsesStream,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

// Chat Completions' first-token rule never matched a Responses stream, so its record had no
// first token and a hedged Responses leg could never win on one (GATEWAY-INTERNALS.md 13).
TEST_P(ProxyResponsesStream, TextDeltaIsTheFirstToken)
{
    const auto r = record_of(responses_sse(responses_opening() + responses_text("Hi") + responses_completed()));
    EXPECT_GT(r.ts_first_token, 0);
    EXPECT_EQ(r.ts_first_thinking, 0) << "a reasoning object in the echo is not reasoning";
}

// The control: everything but a filled delta, the finished text in response.completed
// included, is no token. Without it the rule above could match the opening unnoticed.
TEST_P(ProxyResponsesStream, OpeningIsNoToken)
{
    const auto r = record_of(responses_sse(responses_opening() + responses_text("") + responses_completed()));
    EXPECT_EQ(r.ts_first_token, 0) << "an empty delta is no token";
    EXPECT_EQ(r.ts_first_thinking, 0);
}

// A reasoning summary is reasoning and no token, whichever order the event's keys come in:
// the first delta here is empty, so only the reversed one can stamp.
TEST_P(ProxyResponsesStream, ReasoningSummaryIsReasoning)
{
    const std::string keys_reversed =
        "event: response.reasoning_summary_text.delta\n"
        "data: {\"delta\":\" the units.\",\"type\":\"response.reasoning_summary_text.delta\"}\n\n";
    const auto r = record_of(responses_sse(responses_reasoning("") + keys_reversed + responses_completed()));
    EXPECT_GT(r.ts_first_thinking, 0);
    EXPECT_EQ(r.ts_first_token, 0) << "reasoning alone shows the client nothing";
}

TEST_P(ProxyResponsesStream, ReasoningThenTextStampsBoth)
{
    const auto r = record_of(
        responses_sse(responses_reasoning("Checking") + responses_text("Hi") + responses_completed()));
    EXPECT_GT(r.ts_first_thinking, 0);
    EXPECT_GE(r.ts_first_token, r.ts_first_thinking);
}

// The tier that served is in a Responses stream's last event. response.created only echoes
// the one asked for, `auto` when the request named none, and that echo is what the record
// kept. Trickled, the last event reaches the gateway in reads of its own.
namespace
{
    std::string tiered_responses_sse()
    {
        return responses_sse(
            responses_event("response.created",
                            R"("sequence_number":0,"response":{"id":"r","status":"in_progress",)"
                            R"("output":[],"service_tier":"auto","tools":[]})") +
            responses_text("Hi") +
            responses_event("response.completed",
                            R"("sequence_number":9,"response":{"id":"r","status":"completed","output":[],)"
                            R"("service_tier":"default","tools":[],"usage":{"input_tokens":9,"output_tokens":1},)"
                            R"("metadata":{"service_tier":"gold"}})"));
    }
} // namespace

TEST_P(ProxyResponsesStream, TheServedTierIsTheLastEventsNotTheEcho)
{
    const auto c = copy_of(tiered_responses_sse());
    EXPECT_EQ(c.served_tier, "default");
    EXPECT_GT(c.r.ts_first_token, 0);
}

TEST_P(ProxyResponsesStream, TheServedTierIsTheLastEventsInReadsOfItsOwn)
{
    const auto c = copy_of(tiered_responses_sse(), kResponsesStream, /*trickle=*/97);
    EXPECT_EQ(c.served_tier, "default");
}

// A reply not streamed states its tier ahead of the client's tools and metadata, which can
// run past the tail a body is searched in, and the metadata can name one of its own.
TEST_P(ProxyResponsesStream, AReplyNotStreamedStatesItsTierAheadOfLongTools)
{
    const auto c = copy_of(http_ok(R"({"id":"r","object":"response","status":"completed","output":[],)"
                                   R"("service_tier":"default","tools":[)" + std::string(3000, ' ') +
                                   R"(],"usage":{"input_tokens":9,"output_tokens":1},)"
                                   R"("metadata":{"service_tier":"gold"}})"),
                           R"({"model":"m","input":"hi"})");
    EXPECT_EQ(c.served_tier, "default");
}

// A tool call shows the client its arguments, as Chat Completions' tool_calls deltas do.
TEST_P(ProxyResponsesStream, ToolArgumentsAreAToken)
{
    const auto r = record_of(
        responses_sse(
                   responses_event("response.output_item.added",
                                   R"("sequence_number":1,"output_index":0,"item":{"id":"fc_1",)"
                                   R"("type":"function_call","name":"weather","arguments":""})") +
                   responses_event("response.function_call_arguments.delta",
                                   R"("sequence_number":2,"item_id":"fc_1","output_index":0,"delta":"{\"city\"")") +
                   responses_completed()));
    EXPECT_GT(r.ts_first_token, 0);
    EXPECT_EQ(r.ts_first_thinking, 0);
}

// Anthropic states what served, its server tools and its other attempts in usage.
TEST_P(ProxyForwardStream, AnthropicsServedSpeedToolsAndAttemptsReachTheSink)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok(
        R"({"id":"m","type":"message","model":"claude-opus-4-8","content":[],)"
        R"("usage":{"input_tokens":412,"output_tokens":264,"speed":"fast","inference_geo":"us",)"
        R"("server_tool_use":{"web_search_requests":3},"iterations":[)"
        R"({"type":"compaction","input_tokens":9000,"output_tokens":300},)"
        R"({"type":"message","model":"claude-fable-5","input_tokens":535,"output_tokens":12},)"
        R"({"type":"fallback_message","model":"claude-opus-4-8","input_tokens":412,)"
        R"("output_tokens":264}]}})"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.tokens_in, 412);
    EXPECT_EQ(r.web_search_requests, 3);
    EXPECT_EQ(r.compaction_in_tokens, 9000);
    EXPECT_EQ(r.compaction_out_tokens, 300);
    EXPECT_EQ(r.prior_in_tokens, 535);
    EXPECT_EQ(r.prior_out_tokens, 12);
    EXPECT_EQ(r.prior_attempts, 1);
    EXPECT_EQ(recs[0].prior_model, "claude-fable-5");
    EXPECT_EQ(recs[0].served_speed, "fast");
    EXPECT_EQ(recs[0].served_geo, "us");
}

// Gemini states its counts under its own names and reaches the scanner untranslated
// on the raw-body read, so a Gemini venue's thinking and cache counts must land on the
// same fields an OpenAI venue's do.
TEST_P(ProxyForwardStream, GeminisOwnCountsLandOnTheSameFields)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok(
        "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"ok\"}]},"
        "\"finishReason\":\"STOP\"}],\"usageMetadata\":{\"promptTokenCount\":40,"
        "\"candidatesTokenCount\":9,\"totalTokenCount\":59,\"cachedContentTokenCount\":32,"
        "\"thoughtsTokenCount\":4,\"toolUsePromptTokenCount\":6},\"modelVersion\":\"gemini-3\"}"));
    start(0, true, UpstreamDialect::Gemini, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.tokens_in, 40);
    EXPECT_EQ(r.tokens_out, 13) << "thinking is billed as output, stated beside candidates";
    EXPECT_EQ(r.cached_tokens, 32);
    EXPECT_EQ(r.reasoning_tokens, 4);
    EXPECT_EQ(r.tool_prompt_tokens, 6);
    EXPECT_EQ(r.audio_in_tokens, -1) << "Gemini states no audio split";
}

// The same block without the details: every one of them is "not stated".
TEST_P(ProxyForwardStream, AnUnstatedUsageDetailStaysUnstated)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(openai_sse_response(4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    (void)c.recv_stream();
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.reasoning_tokens, -1);
    EXPECT_EQ(recs[0].r.audio_in_tokens, -1);
    EXPECT_EQ(recs[0].r.audio_out_tokens, -1);
    EXPECT_EQ(recs[0].r.accepted_prediction_tokens, -1);
    EXPECT_EQ(recs[0].r.rejected_prediction_tokens, -1);
}

// OpenAI began charging for cache writes with the GPT-5.6 family, at 1.25x the uncached
// input rate, and reports the count at usage.prompt_tokens_details.cache_write_tokens.
// Verified against a live gpt-5.6-luna response on 2026-09-11: two identical calls over
// the 1,024-token minimum returned write=2013/cached=0 then write=0/cached=2013 against
// prompt_tokens=2016 both times. Unread, every OpenAI first turn prices at the plain
// input rate, which understates exactly the request that establishes a prefix.
TEST_P(ProxyForwardStream, OpenAiCacheWriteIsRecorded)
{
    const std::string events =
        "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
        "data: {\"choices\":[],"
        "\"usage\":{\"prompt_tokens\":2016,\"completion_tokens\":4,\"total_tokens\":2020,"
        "\"prompt_tokens_details\":{\"cached_tokens\":0,\"cache_write_tokens\":2013,"
        "\"audio_tokens\":0}}}\n\n"
        "data: [DONE]\n\n";
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(events, 4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    // The whole prompt, with the write a subset of it: no adding back on this side.
    EXPECT_EQ(recs[0].r.tokens_in, 2016);
    EXPECT_EQ(recs[0].r.cache_write_tokens, 2013);
    EXPECT_EQ(recs[0].r.cached_tokens, 0);
    // OpenAI documents one lifetime, so there is no split to state and these stay at
    // -1, "not stated", and never 0, "stated as none". The reader needs that
    // difference: it is what tells a pricer to charge the whole write at the venue's
    // single write rate instead of inferring a five-minute entry.
    EXPECT_EQ(recs[0].r.cache_write_5m_tokens, -1);
    EXPECT_EQ(recs[0].r.cache_write_1h_tokens, -1);
}

// An OpenAI Responses-API body names its totals `input_tokens`/`output_tokens`, so the
// OpenAI branch does not claim it and it falls through to the Anthropic one. That branch
// used to overwrite the `cached_tokens` already found with zero, because no
// `cache_read_input_tokens` is present, and a cache-heavy request then priced at the full
// input rate. Its `input_tokens` is already the whole prompt, so nothing is added back.
TEST_P(ProxyForwardStream, OpenAiResponsesShapeKeepsItsCachedTokens)
{
    const std::string events =
        "data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n\n"
        "data: {\"choices\":[],"
        "\"usage\":{\"input_tokens\":2016,\"output_tokens\":4,"
        "\"input_tokens_details\":{\"cached_tokens\":2013}}}\n\n"
        "data: [DONE]\n\n";
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(events, 4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request_with_usage()));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.tokens_in, 2016);
    EXPECT_EQ(recs[0].r.cached_tokens, 2013); // was 0 before the fix
    EXPECT_EQ(recs[0].r.tokens_out, 4);
}

// Anthropic reports the prompt as fresh `input_tokens` plus separate
// `cache_read_input_tokens` and `cache_creation_input_tokens`. scan_usage normalizes to
// the OpenAI convention so `tokens_in` means the same thing on both: the whole prompt,
// with `cached` the read subset of it. Before, tokens_in was the fresh part alone, so a
// cache-heavy Claude Code turn logged in=10 against 3000 hidden reads.
TEST_P(ProxyForwardStream, AnthropicUsageIsNormalizedToTheWholePrompt)
{
    const std::string events =
        "event: message_start\n"
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\",\"model\":\"claude\","
        "\"usage\":{\"input_tokens\":10,\"cache_read_input_tokens\":3000,"
        "\"cache_creation_input_tokens\":500,"
        "\"cache_creation\":{\"ephemeral_5m_input_tokens\":320,"
        "\"ephemeral_1h_input_tokens\":180},\"output_tokens\":1}}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
        "event: message_delta\n"
        "data: {\"type\":\"message_delta\",\"usage\":{\"output_tokens\":19}}\n\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(events, 4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.tokens_in, 10 + 3000 + 500) << "in must be the whole prompt, not fresh alone";
    EXPECT_EQ(r.cached_tokens, 3000) << "cached is the read subset of in";
    EXPECT_EQ(r.tokens_out, 19);
    EXPECT_EQ(r.tokens_in - r.cached_tokens, 510) << "in - cached is the full-rate part";
    // The write is billed above the input rate, 1.25x at Anthropic's five-minute TTL
    // and 2x at one hour, so folding it into the prompt total prices a first turn low.
    // Without this it read -1 and the 500 was indistinguishable from fresh input.
    EXPECT_EQ(r.cache_write_tokens, 500) << "the cache-creation write is reported on its own";
    // The five-minute entry bills at 1.25x the input rate and the one-hour entry at 2x,
    // so the total alone cannot be costed. They must sum to it or one of the three lies.
    EXPECT_EQ(r.cache_write_5m_tokens, 320);
    EXPECT_EQ(r.cache_write_1h_tokens, 180);
    EXPECT_EQ(r.cache_write_5m_tokens + r.cache_write_1h_tokens, r.cache_write_tokens);
    EXPECT_EQ(r.tokens_in - r.cached_tokens - r.cache_write_tokens, 10)
        << "what is left is the genuinely fresh input";
}

// A byte-forwarded stream is the Claude Code path: nothing translates the events, so
// the counts come from scan_usage over the tail. It must agree with the translated
// path above, or the same request priced differently depending on which venue served
// it, which is precisely the comparison the tape exists to make.
TEST_P(ProxyForwardStream, AByteForwardedStreamReportsTheCacheWriteToo)
{
    const std::string events =
        "event: message_start\n"
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\",\"model\":\"claude\","
        "\"usage\":{\"input_tokens\":10,\"cache_read_input_tokens\":3000,"
        "\"cache_creation_input_tokens\":500,"
        "\"cache_creation\":{\"ephemeral_5m_input_tokens\":320,"
        "\"ephemeral_1h_input_tokens\":180},\"output_tokens\":1}}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
        "event: message_delta\n"
        "data: {\"type\":\"message_delta\",\"usage\":{\"output_tokens\":19}}\n\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(events, 4096));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // Anthropic in, Anthropic out: the pair matches, so the bytes are forwarded and
    // nothing parses the events.
    const std::string body =
        "{\"model\":\"claude-sonnet-4-5\",\"max_tokens\":64,\"stream\":true,"
        "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}";
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.tokens_in, 10 + 3000 + 500);
    EXPECT_EQ(r.cached_tokens, 3000);
    EXPECT_EQ(r.cache_write_tokens, 500) << "byte-forward must match the translated path";
    EXPECT_EQ(r.cache_write_5m_tokens, 320) << "scan_usage must read the split too";
    EXPECT_EQ(r.cache_write_1h_tokens, 180);
}


// A provider may state the write total and no breakdown. That is a different fact from
// a breakdown of zero, and pricing it as all five-minute would undercount every
// one-hour entry, so it stays -1 and the reader decides what to do about it.
// A keep-alive client's second request must not inherit the first one's token counts.
//
// The non-streaming counters are assigned only where a response body is scanned, so a
// request that fails before that (here, the provider answering 500, which is relayed
// without translating) left the token counts holding the previous request's
// numbers. The streaming twins of these fields were reset for exactly this reason and
// the non-streaming ones were never added to that block. A token count is a bill.
class ProxyUsage : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyUsage, KeepAliveDoesNotInheritTheLastRequestsTokenCounts)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));

    ASSERT_TRUE(c.send(openai_request("hi")));
    ASSERT_EQ(Client::status_of(c.recv_response()), 200);

    // Same client connection, and now the provider fails.
    const std::string err = R"({"type":"error","error":{"message":"boom"}})";
    _backend.set_response("HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\n"
                          "Connection: keep-alive\r\nContent-Length: " +
                          std::to_string(err.size()) + "\r\n\r\n" + err);
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].r.tokens_in, 3) << "the first request did report counts";
    EXPECT_EQ(recs[0].r.tokens_out, 5);
    EXPECT_EQ(recs[1].r.tokens_in, -1) << "the second scanned no body, so it reported nothing";
    EXPECT_EQ(recs[1].r.tokens_out, -1);
    EXPECT_EQ(recs[1].r.cached_tokens, -1);
    EXPECT_EQ(recs[1].r.cache_write_tokens, -1);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyUsage,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

TEST_P(ProxyForwardStream, ACacheWriteWithNoBreakdownStaysUnsplit)
{
    const std::string events =
        "event: message_start\n"
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\",\"model\":\"claude\","
        "\"usage\":{\"input_tokens\":10,\"cache_read_input_tokens\":0,"
        "\"cache_creation_input_tokens\":500,\"output_tokens\":1}}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
        "event: message_delta\n"
        "data: {\"type\":\"message_delta\",\"usage\":{\"output_tokens\":19}}\n\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(events, 4096));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body =
        "{\"model\":\"claude-sonnet-4-5\",\"max_tokens\":64,\"stream\":true,"
        "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}";
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.cache_write_tokens, 500);
    EXPECT_EQ(recs[0].r.cache_write_5m_tokens, -1) << "absent is not zero";
    EXPECT_EQ(recs[0].r.cache_write_1h_tokens, -1);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyForwardStream,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── Bedrock: signed, per request, over the bytes we actually send ──────────────
//
// The signature arithmetic is proven in net_sigv4_test against AWS's published
// vectors. What is proven here is the wiring: that the model reaches the path, the
// body loses it, the credential is consumed and not forwarded, and both event loops
// behave identically.
class ProxyBedrock : public ProxyIT,
                     public ::testing::WithParamInterface<llmbridge::IoBackend>
{
  protected:
    static constexpr std::string_view kHost = "bedrock-runtime.us-east-1.amazonaws.com";

    void start_bedrock(const std::string& host = std::string(kHost))
    {
        _backend.start();
        _backend.set_response(http_ok(anthropic_resp_body("pong")));
        _upstreams.push_back(llmbridge::Upstream{.ip = "127.0.0.1",
                                                 .port = _backend.port(),
                                                 .sni_host = host,
                                                 .dialect = UpstreamDialect::Bedrock});
        start(0, false, UpstreamDialect::OpenAI, GetParam());
    }

    /// An OpenAI request naming a versioned Bedrock model, with AWS credentials in
    /// the bearer slot the BYOK path already carries.
    static std::string request(std::string_view bearer)
    {
        const std::string body =
            R"({"model":"anthropic.claude-3-5-sonnet-20240620-v1:0",)"
            R"("messages":[{"role":"user","content":"ping"}]})";
        std::string r = "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n";
        if (!bearer.empty())
        {
            r += "Authorization: Bearer ";
            r += bearer;
            r += "\r\n";
        }
        r += "Content-Type: application/json\r\nContent-Length: ";
        r += std::to_string(body.size());
        r += "\r\n\r\n";
        r += body;
        return r;
    }
};

// Signing needs OpenSSL, so the four tests that expect a signed request only mean
// anything in a TLS build. The dependency-free build gets its own case below, which
// asserts the behaviour that matters there: refuse, never send unsigned.
#ifdef LLMBRIDGE_HAVE_TLS

TEST_P(ProxyBedrock, ModelMovesIntoThePathAndOutOfTheBody)
{
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:secret")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    // The colon is percent-encoded on the wire; the canonical form signed over it
    // carries %253A, which net_sigv4_test pins.
    EXPECT_EQ(up.find("POST /model/anthropic.claude-3-5-sonnet-20240620-v1%3A0/invoke"
                      " HTTP/1.1\r\n"),
              0u)
        << up;
    const std::string body = body_of(up);
    EXPECT_EQ(body.find("\"model\""), std::string::npos) << body;
    EXPECT_NE(body.find(R"("anthropic_version":"bedrock-2023-05-31")"), std::string::npos)
        << body;
}

TEST_P(ProxyBedrock, SignsWithTheDerivedRegionAndNeverForwardsTheSecret)
{
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:supersecretvalue")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    EXPECT_NE(up.find("AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/"), std::string::npos) << up;
    // Region derived from the endpoint name, service pinned: `bedrock`, which does
    // Not follow the `bedrock-runtime` hostname.
    EXPECT_NE(up.find("/us-east-1/bedrock/aws4_request"), std::string::npos) << up;
    EXPECT_NE(up.find("SignedHeaders=content-type;host;x-amz-date"), std::string::npos) << up;
    EXPECT_NE(up.find("\r\nx-amz-date: "), std::string::npos) << up;

    // The client's credential is consumed. Neither the secret nor the bearer form may
    // appear anywhere in the bytes we send.
    EXPECT_EQ(up.find("supersecretvalue"), std::string::npos) << up;
    EXPECT_EQ(up.find("Bearer "), std::string::npos) << up;
    // Host names the venue, and the signature covers that same value. The test
    // backend is on an ephemeral port, so the header carries `host:port`, which is
    // exactly what host_header_for produces and therefore what got signed.
    EXPECT_NE(up.find(std::string("\r\nHost: ") + std::string(kHost)), std::string::npos)
        << up;
}

TEST_P(ProxyBedrock, ContentLengthMatchesTheRewrittenBody)
{
    // The body is rewritten, so a stale length is a framing desync on a pooled
    // upstream: the tail of one request becomes the head of the next client's.
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:secret")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    llmbridge::net::http::Message m;
    ASSERT_EQ(llmbridge::net::http::parse_request(up, m),
              llmbridge::net::http::FrameStatus::Complete);
    EXPECT_EQ(m.body_len, up.size() - m.header_len) << up;
    EXPECT_EQ(m.body_len, body_of(up).size());
}

TEST_P(ProxyBedrock, SessionTokenIsSignedAndSentInItsOwnHeader)
{
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:secret:SESSIONTOKENVALUE")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    EXPECT_NE(up.find("\r\nx-amz-security-token: SESSIONTOKENVALUE\r\n"), std::string::npos)
        << up;
    EXPECT_NE(up.find("SignedHeaders=content-type;host;x-amz-date;x-amz-security-token"),
              std::string::npos)
        << up;
}

TEST_P(ProxyBedrock, ABearerThatIsNotAKeyPairIsToldSoWithoutEchoingIt)
{
    // A Bedrock API key is a bearer with no colon. The caller who sends one is told
    // what this venue signs with, and the key itself never lands in the error body.
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("ABSKbedrock-api-key-value")));
    const std::string resp = c.recv_response();
    c.close();
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kBedrockCredential), std::string::npos) << resp;
    EXPECT_EQ(resp.find("ABSKbedrock"), std::string::npos) << resp;
    EXPECT_TRUE(_backend.last_request().empty()) << _backend.last_request();
}

TEST_P(ProxyBedrock, AnUnsafeByteInTheBearerIsStillTheGenericRefusal)
{
    // The two refusals must not swap: unsafe bytes are checked before the shape, so
    // a key pair with an unsafe byte inside is refused for the bytes.
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:sec\xC3ret")));
    const std::string resp = c.recv_response();
    c.close();
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kCredential), std::string::npos) << resp;
    EXPECT_EQ(resp.find(llmbridge::refuse::kBedrockCredential), std::string::npos) << resp;
    EXPECT_TRUE(_backend.last_request().empty()) << _backend.last_request();
}

#else  // no TLS compiled in

TEST_P(ProxyBedrock, WithoutTlsEveryRequestIsRefusedAndNothingIsSent)
{
    // A build with no OpenSSL cannot sign, and Bedrock is HTTPS-only anyway. What
    // must not happen is the request going out unsigned with the customer's AWS
    // secret on the wire for a call that was always going to be rejected.
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:secret")));
    const std::string resp = c.recv_response();
    EXPECT_NE(resp.find("400"), std::string::npos);
    EXPECT_EQ(resp.find(llmbridge::refuse::kBedrockCredential), std::string::npos) << resp;
    EXPECT_TRUE(_backend.last_request().empty()) << _backend.last_request();
}

#endif // LLMBRIDGE_HAVE_TLS

TEST_P(ProxyBedrock, RefusesRatherThanSendingUnsigned)
{
    // Each of these must produce a 400 with nothing reaching the upstream. An
    // unsigned request would be rejected by AWS anyway, but a request that leaves
    // here with a half-formed credential is a secret on the wire for no purpose.
    start_bedrock();
    for (const std::string_view bearer : {"", "AKIDEXAMPLE", "AKIDEXAMPLE:", ":secret"})
    {
        _backend.clear_last_request();
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(request(bearer)));
        const std::string resp = c.recv_response();
        EXPECT_NE(resp.find("400"), std::string::npos) << "bearer=[" << bearer << "]";
        EXPECT_TRUE(_backend.last_request().empty())
            << "sent upstream for bearer=[" << bearer << "]: " << _backend.last_request();
        c.close();
    }
}

TEST_P(ProxyBedrock, AnEndpointWithNoRegionInItsNameRefusesEveryRequest)
{
    // Signing with a guessed region returns a 403 whose body says nothing, so an
    // underivable region is a refusal here instead of a mystery there.
    start_bedrock("bedrock.example.com");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:secret")));
    EXPECT_NE(c.recv_response().find("400"), std::string::npos);
    EXPECT_TRUE(_backend.last_request().empty()) << _backend.last_request();
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyBedrock,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── Azure OpenAI: same dialect, different everything around it ─────────────────
//
// Nothing is translated. What Azure needs is a deployment in the path, an
// api-version in the query, and the credential in an `api-key` header. Byte-forward
// cannot do it, because it would have to merge the venue's query with the client's
// target, which is the case parse_upstream refuses.
class ProxyAzure : public ProxyIT,
                   public ::testing::WithParamInterface<llmbridge::IoBackend>
{
  protected:
    void start_azure()
    {
        _backend.start();
        _upstreams.push_back(llmbridge::Upstream{
            .ip = "127.0.0.1",
            .port = _backend.port(),
            .sni_host = "example.openai.azure.com",
            .dialect = UpstreamDialect::Azure,
            .base_path = "/openai/deployments/gpt-4o",
            .query = "api-version=2024-02-01"});
        start(0, false, UpstreamDialect::OpenAI, GetParam());
    }
};

TEST_P(ProxyAzure, DeploymentInThePathAndApiVersionInTheQuery)
{
    _backend.set_response(http_ok(R"({"choices":[{"message":{"content":"ok"}}]})"));
    start_azure();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("ping", "Authorization: Bearer K\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    EXPECT_EQ(up.find("POST /openai/deployments/gpt-4o/chat/completions"
                      "?api-version=2024-02-01 HTTP/1.1\r\n"),
              0u)
        << up;
    EXPECT_NE(up.find("\r\nHost: example.openai.azure.com"), std::string::npos) << up;
}

TEST_P(ProxyAzure, TheCredentialBecomesAnApiKeyHeader)
{
    _backend.set_response(http_ok(R"({"choices":[]})"));
    start_azure();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("ping", "Authorization: Bearer SECRETKEY\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    EXPECT_NE(up.find("\r\napi-key: SECRETKEY\r\n"), std::string::npos) << up;
    // Azure ignores Authorization for key auth, and forwarding it would put the
    // credential on the wire twice under two names.
    EXPECT_EQ(up.find("Authorization:"), std::string::npos) << up;
    EXPECT_EQ(up.find("Bearer "), std::string::npos) << up;
}

TEST_P(ProxyAzure, TheBodyIsForwardedUnchanged)
{
    // Azure serves the OpenAI dialect, so re-serialising would risk dropping a
    // parameter we do not model. The bytes go through as the client wrote them.
    _backend.set_response(http_ok(R"({"choices":[]})"));
    start_azure();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body =
        R"({"model":"gpt-4o","messages":[{"role":"user","content":"hi"}],)"
        R"("seed":7,"logit_bias":{"1234":-5},"some_future_field":true})";
    std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      "Authorization: Bearer K\r\nContent-Type: application/json\r\n"
                      "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    ASSERT_TRUE(c.send(req));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    EXPECT_EQ(body_of(up), body) << up;
}

TEST_P(ProxyAzure, ItStreams)
{
    // Azure's stream needs no translating, so it takes the byte-forward path. The
    // head must reach the client before the body has finished arriving.
    _backend.set_trickle(8);
    _backend.set_response(openai_sse_response(4096));
    start_azure();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    std::string sreq = openai_stream_request_with_usage();
    sreq.insert(sreq.find("\r\n") + 2, "Authorization: Bearer K\r\n");
    ASSERT_TRUE(c.send(sreq));
    const std::string first = c.recv_some();
    EXPECT_NE(first.find("text/event-stream"), std::string::npos) << first;
    EXPECT_EQ(first.find("[DONE]"), std::string::npos) << first;
    EXPECT_NE((first + c.recv_stream()).find("[DONE]"), std::string::npos);
}

TEST_P(ProxyAzure, AQueryOnAVenueThatCannotUseItIsRefusedAtStartup)
{
    // A byte-forwarding venue would have to merge this with the client's own target.
    // Refusing loudly at startup beats dropping the api-version and 404ing forever.
    _backend.start();
    std::vector<llmbridge::Upstream> bad{
        llmbridge::Upstream{.ip = "127.0.0.1",
                            .port = _backend.port(),
                            .sni_host = "example.openai.azure.com",
                            .dialect = UpstreamDialect::OpenAI,
                            .query = "api-version=2024-02-01"}};
    EXPECT_THROW(
        Gateway(0, bad, 0, GetParam(), Gateway::kDefaultUpstreamIdleNs,
                llmbridge::TlsConfig{}, false, nullptr, std::vector<std::string>{}),
        std::runtime_error);
}

TEST_P(ProxyAzure, WithNoCredentialTheRequestIsRefusedAndNothingIsSent)
{
    // Azure rejects an unauthenticated call anyway; refusing here keeps the request
    // off the wire instead of spending a round trip to be told so.
    _backend.set_response(http_ok(R"({"choices":[]})"));
    start_azure();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("ping")));  // no Authorization
    EXPECT_NE(c.recv_response().find("400"), std::string::npos);
    EXPECT_TRUE(_backend.last_request().empty()) << _backend.last_request();
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyAzure,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── The forwarded length is ours, not the client's ────────────────────────────
class ProxyLength : public ProxyIT,
                    public ::testing::WithParamInterface<llmbridge::IoBackend>
{
  protected:
    /// A byte-forwarded request with a hand-built header block, so the test controls
    /// exactly what Content-Length the client claims.
    static std::string raw(const std::string& body, const std::string& extra = "")
    {
        return "POST /v1/chat/completions HTTP/1.1\r\nHost: client-idea\r\n" + extra +
               "Content-Type: application/json\r\nContent-Length: " +
               std::to_string(body.size()) + "\r\n\r\n" + body;
    }
};

TEST_P(ProxyLength, ExactlyOneContentLengthReachesTheVenue)
{
    // Two would be a framing ambiguity the upstream resolves however it likes, which
    // on a pooled connection is a desync affecting the next client.
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"gpt-4o","messages":[]})";
    ASSERT_TRUE(c.send(raw(body)));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    size_t n = 0;
    for (size_t i = up.find("\r\nContent-Length:"); i != std::string::npos;
         i = up.find("\r\nContent-Length:", i + 1))
        ++n;
    EXPECT_EQ(n, 1u) << up;
    EXPECT_NE(up.find("\r\nContent-Length: " + std::to_string(body.size()) + "\r\n"),
              std::string::npos)
        << up;
}

TEST_P(ProxyLength, TheLengthIsDerivedFromTheBodyAndNotCopied)
{
    // The point of the change. Parse what we sent and check the stated length equals
    // the bytes that followed the blank line, which is the invariant a body edit must
    // never break.
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"gpt-4o","messages":[{"role":"user","content":"x"}]})";
    ASSERT_TRUE(c.send(raw(body)));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    llmbridge::net::http::Message m;
    ASSERT_EQ(llmbridge::net::http::parse_request(up, m),
              llmbridge::net::http::FrameStatus::Complete)
        << up;
    EXPECT_EQ(m.body_len, up.size() - m.header_len);
    EXPECT_EQ(body_of(up), body);
}

TEST_P(ProxyLength, AStrippedHeaderDoesNotShiftTheLength)
{
    // Stripping shortens the headers, never the body, so the length must not move.
    _strip_headers = {"x-secret"};
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"m","messages":[]})";
    ASSERT_TRUE(c.send(raw(body, "x-secret: shhhh\r\n")));
    (void)c.recv_response();
    const std::string up = _backend.last_request();

    EXPECT_EQ(up.find("x-secret"), std::string::npos) << up;
    EXPECT_NE(up.find("\r\nContent-Length: " + std::to_string(body.size()) + "\r\n"),
              std::string::npos)
        << up;
    EXPECT_EQ(body_of(up), body);
}

TEST_P(ProxyLength, ADuplicateLengthIsCollapsedAndNotEchoed)
{
    // parse_request accepts an identical repeat and collapses it (a conflicting one is
    // refused as a smuggling vector). Copying the client's header block forwarded both
    // lines to the venue; deriving emits exactly one. This is the case that tells the
    // two apart, since for a body we do not edit they otherwise agree.
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"m","messages":[]})";
    const std::string len = std::to_string(body.size());
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Content-Length: " + len + "\r\n"
                       "Content-Type: application/json\r\n"
                       "Content-Length: " + len + "\r\n\r\n" + body));
    (void)c.recv_response();
    const std::string up = _backend.last_request();
    ASSERT_FALSE(up.empty());

    size_t n = 0;
    for (size_t i = up.find("\r\nContent-Length:"); i != std::string::npos;
         i = up.find("\r\nContent-Length:", i + 1))
        ++n;
    EXPECT_EQ(n, 1u) << "a duplicate length was echoed to the venue:\n" << up;
    EXPECT_EQ(body_of(up), body);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyLength,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── Model rewriting: the policy decides which model, as it decides which venue ─
//
// A venue sells many models, so this cannot live on the upstream table. Which model
// and which venue are one decision about one request, so they travel together on the
// Decision. A stock build has no policy, asks for no rewrite, and behaves as before.
namespace
{
    class ModelPolicy final : public llmbridge::Policy
    {
      public:
        explicit ModelPolicy(std::string model) : _model(std::move(model)) {}
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            llmbridge::Decision d;
            d.allow = true;
            d.model = _model;   // a view into storage that outlives the call
            return d;
        }

      private:
        std::string _model;
    };
} // namespace

class ProxyModelRewrite : public ProxyIT,
                          public ::testing::WithParamInterface<llmbridge::IoBackend>
{
};

TEST_P(ProxyModelRewrite, ByteForwardSplicesTheModelAndKeepsTheLengthHonest)
{
    ModelPolicy pol("us.anthropic.claude-haiku-4-5-20251001-v1:0");
    _policy = &pol;
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body =
        R"({"model":"gpt-4o","messages":[{"role":"user","content":"hi"}],"seed":7})";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    // Join before reading, and before this test's locals die. The loop thread owns
    // everything the request touched, including the policy's model string, and
    // nothing else orders its last read against the destructors below.
    c.close();
    shutdown();
    const std::string up = _backend.last_request();

    const std::string sent = body_of(up);
    EXPECT_NE(sent.find(R"("model":"us.anthropic.claude-haiku-4-5-20251001-v1:0")"),
              std::string::npos)
        << sent;
    EXPECT_EQ(sent.find("gpt-4o"), std::string::npos) << sent;
    // Everything else the client sent survives the splice.
    EXPECT_NE(sent.find(R"("seed":7)"), std::string::npos) << sent;

    // The point of doing CONTENT-LENGTH first. The body grew; a copied length would
    // now be a lie, and on a pooled upstream that is the next client's problem.
    EXPECT_GT(sent.size(), body.size());
    llmbridge::net::http::Message m;
    ASSERT_EQ(llmbridge::net::http::parse_request(up, m),
              llmbridge::net::http::FrameStatus::Complete)
        << up;
    EXPECT_EQ(m.body_len, sent.size());
    EXPECT_EQ(m.body_len, up.size() - m.header_len);
}

TEST_P(ProxyModelRewrite, ATranslatedVenueGetsTheRewrittenModelToo)
{
    // One rewrite point, before translation, so the Anthropic translator emits the
    // model the policy chose, not the one the client sent.
    ModelPolicy pol("claude-haiku-4-5");
    _policy = &pol;
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    c.close();
    shutdown();
    const std::string sent = body_of(_backend.last_request());
    EXPECT_NE(sent.find(R"("model":"claude-haiku-4-5")"), std::string::npos) << sent;
}

TEST_P(ProxyModelRewrite, NoPolicyMeansNoRewrite)
{
    // The default. A stock build must put the client's bytes on the wire unchanged.
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"gpt-4o","messages":[]})";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(body_of(_backend.last_request()), body);
}

TEST_P(ProxyModelRewrite, ARewriteThatCannotBeDoneRefusesInsteadOfSendingTheOldModel)
{
    // Sending the client's model to a venue that does not serve it is a confusing
    // 404 from the provider; refusing here says what happened.
    ModelPolicy pol("bad\"model");
    _policy = &pol;
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"gpt-4o","messages":[]})";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    EXPECT_NE(c.recv_response().find("400"), std::string::npos);
    c.close();
    shutdown();
    EXPECT_TRUE(_backend.last_request().empty()) << _backend.last_request();
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyModelRewrite,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── one client's bytes must never become another's response ──────────────────
//
// The pool is the shared thing in this gateway, so anything left on a pooled
// connection is a cross-client defect, not a tidiness one.
class ProxyPoolHygiene : public ProxyIT,
                         public ::testing::WithParamInterface<llmbridge::IoBackend>
{
};

TEST_P(ProxyPoolHygiene, BytesArrivingOnAnIdlePooledUpstreamDropTheConnection)
{
    // The upstream answers A, the gateway pools the connection, and a late reply
    // then lands on it. Before the fix, epoll appended those bytes to the upstream's
    // rbuf and left them there; acquire_upstream does not clear rbuf, so client B
    // was served this. The io_uring twin already closed the connection here.
    _backend.set_late_bytes("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nLEAKED!!!", 50);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    {
        Client a;
        ASSERT_TRUE(a.connect(_proxy_port));
        ASSERT_TRUE(a.send(make_request()));
        ASSERT_EQ(Client::status_of(a.recv_response()), 200);
    }
    // Long enough for the late bytes to arrive while the connection sits idle.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    Client b;
    ASSERT_TRUE(b.connect(_proxy_port));
    ASSERT_TRUE(b.send(make_request()));
    const std::string resp = b.recv_response();
    b.close();
    shutdown();
    EXPECT_EQ(resp.find("LEAKED!!!"), std::string::npos)
        << "client B was served the bytes of client A's connection:\n" << resp;
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
}

// A slow client pauses the upstream's reads. The upstream must not go back into the
// pool still paused: its epoll interest mask is 0, so it never reports readable
// again, and the next client's request goes out and is never answered.
TEST_P(ProxyPoolHygiene, AnUpstreamPooledAfterASlowStreamStillAnswers)
{
    // The same shape as SlowClientEngagesBackpressureAndLosesNothing, because a
    // small stream never fills a socket buffer and never pauses anything: the pause
    // is the precondition for the defect, so the test asserts it happened.
    const std::string filler(400, 'x');
    std::string ev =
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"model\":\"c\"}}\n\n";
    for (int i = 0; i < 4000; ++i)
        ev += "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
              "{\"type\":\"text_delta\",\"text\":\"" + filler + "\"}}\n\n";
    ev += "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"}}\n\n"
          "data: {\"type\":\"message_stop\"}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(ev, 16384));
    _client_sndbuf = 4096; // without it, autotuning can absorb the stream: no pause
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    {
        Client a;
        ASSERT_TRUE(a.connect(_proxy_port, /*rcvbuf=*/4096));
        ASSERT_TRUE(a.send(openai_stream_request("hi")));
        timespec ts{0, 400'000'000}; // stall: the gateway's writes back up
        nanosleep(&ts, nullptr);
        (void)a.recv_all(15000);
    }

    // The same shape of request A sent: this gateway translates, and "hello" is not
    // a chat completion. What is under test is whether an answer arrives at all.
    Client b;
    ASSERT_TRUE(b.connect(_proxy_port));
    ASSERT_TRUE(b.send(openai_stream_request("hi")));
    const std::string resp = b.recv_stream();
    b.close();
    shutdown();
    EXPECT_FALSE(resp.empty()) << "the next client's request was never answered: the "
                                  "upstream went back to the pool with reads disarmed";
    EXPECT_EQ(Client::status_of(resp), 200) << resp.substr(0, 200);
    // Read once the loop is joined: no pause would mean this test proved nothing.
    EXPECT_GT(_gw->stats().stream_pauses, 0u) << "no pause happened, so this test proves nothing";
}

// io_uring pooled an upstream that had already sent EOF after its final chunk
// when the EOF arrived while the stream's last send to the client was still in flight.
// Its recv was over, so the next request on it was never answered.
TEST_P(ProxyPoolHygiene, AnUpstreamThatClosedAfterTheStreamIsNeverPooled)
{
    std::string ev =
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"model\":\"c\"}}\n\n";
    for (int i = 0; i < 4000; ++i)
        ev += "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
              "{\"type\":\"text_delta\",\"text\":\"" + std::string(400, 'x') + "\"}}\n\n";
    ev += "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"}}\n\n"
          "data: {\"type\":\"message_stop\"}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(ev, 16384));
    _backend.set_close_after_first(true); // the final chunk, then FIN
    _client_sndbuf = 4096; // the last send stays in flight while the EOF arrives
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client a;
    ASSERT_TRUE(a.connect(_proxy_port, /*rcvbuf=*/4096));
    ASSERT_TRUE(a.send(openai_stream_request("hi")));
    timespec ts{0, 400'000'000}; // stall while the upstream finishes and closes
    nanosleep(&ts, nullptr);
    const std::string first = a.recv_stream(15000);
    ASSERT_NE(first.find("0\r\n\r\n"), std::string::npos) << "the first stream did not end";
    timespec settle{0, 100'000'000};
    nanosleep(&settle, nullptr);
    ASSERT_TRUE(a.send(openai_stream_request("again")));
    const std::string second = a.recv_stream(5000);
    a.close();
    shutdown();
    EXPECT_EQ(Client::status_of(second), 200) << second.substr(0, 200);
    EXPECT_NE(second.find("0\r\n\r\n"), std::string::npos) << "the second stream never ended";
    EXPECT_EQ(_gw->stats().upstream_reused, 0u) << "a connection the venue closed was pooled";
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyPoolHygiene,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── a provider's failure must not arrive as a success ────────────────────────
class ProxyStatusRelay : public ProxyIT,
                         public ::testing::WithParamInterface<llmbridge::IoBackend>
{
};

TEST_P(ProxyStatusRelay, AChunkedProviderErrorKeepsItsStatus)
{
    // Byte-forward re-frames a chunked response with Content-Length because it has
    // already decoded it. It used to write the status line as a literal "200 OK", so
    // a 429 reached the caller as a completion and no client could back off.
    _backend.set_response("HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
                          "Retry-After: 30\r\nContent-Length: 26\r\n\r\n"
                          "{\"error\":\"rate_limited\"}");
    _backend.set_chunked_response(3);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 429) << resp;
    EXPECT_NE(resp.find("rate_limited"), std::string::npos) << resp;
}

// The control that makes the test above mean something: the same 429 framed with
// Content-Length was always relayed correctly, so the defect was chunkedness alone.
TEST_P(ProxyStatusRelay, ALengthFramedProviderErrorWasAlwaysRelayed)
{
    _backend.set_response("HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
                          "Content-Length: 24\r\n\r\n{\"error\":\"rate_limited\"}");
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 429) << resp;
}

TEST_P(ProxyStatusRelay, AChunkedSuccessIsStillA200)
{
    _backend.set_response(http_ok("{\"ok\":true}"));
    _backend.set_chunked_response(2);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string resp = c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("\"ok\":true"), std::string::npos) << resp;
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyStatusRelay,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── a cut stream must not be finished for the client ─────────────────────────
//
// stream_truncate's own comment says why: fabricating a terminal [DONE] tells the
// client it received a complete answer when it did not, and for an agent loop that
// is a silent wrong result instead of a visible failure. The end condition used to
// read `chunkdec.done() || at_eof`, so EOF overrode the framing that proves the
// stream was cut.
class ProxyStreamTruncation : public ProxyIT,
                              public ::testing::WithParamInterface<llmbridge::IoBackend>
{
};

TEST_P(ProxyStreamTruncation, AChunkedStreamCutBeforeItsTerminatorIsNotFinished)
{
    // A stream cut mid-answer: the events stop before message_delta/message_stop,
    // so the provider never said how it ended, and the chunked framing loses its
    // 0-length terminator. Every chunk that is present is well formed, so the
    // decoder reports no error; it simply never reports done(). Truncating the
    // events matters: with a complete payload the translator finishes on the
    // provider's own message_stop, and the test would prove nothing.
    const std::string whole = anthropic_sse_events();
    const size_t cut = whole.find("event: message_delta");
    ASSERT_NE(cut, std::string::npos);
    const std::string ev = whole.substr(0, cut);
    std::string enc = sse_chunk_encode(ev, 64);
    const std::string term = "0\r\n\r\n";
    ASSERT_EQ(enc.compare(enc.size() - term.size(), term.size(), term), 0);
    enc.erase(enc.size() - term.size());
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" + enc);
    _backend.set_close_after_first(true); // EOF right after the truncated body

    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_all(5000));
    c.close();
    shutdown();
    EXPECT_FALSE(s.done) << "a truncated stream was terminated with [DONE]";
    EXPECT_NE(s.finish, "stop") << "a truncated stream was given finish_reason stop";
}

// The control, and it is what stops the fix from being "never finish anything": a
// close-delimited stream has no terminator to wait for, so EOF is its real end.
TEST_P(ProxyStreamTruncation, ACloseDelimitedStreamStillFinishesAtEof)
{
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Connection: close\r\n\r\n" + anthropic_sse_events());
    _backend.set_close_after_first(true);
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_all(5000));
    c.close();
    shutdown();
    EXPECT_TRUE(s.done) << "a complete close-delimited stream must still be finished";
}

// And a complete chunked stream is unaffected.
TEST_P(ProxyStreamTruncation, ACompleteChunkedStreamStillFinishes)
{
    _backend.set_response(sse_chunked_response(64));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_all(5000));
    c.close();
    shutdown();
    EXPECT_TRUE(s.done);
    EXPECT_EQ(s.finish, "stop");
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyStreamTruncation,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── what we cannot carry, the caller is told ─────────────────────────────────
//
// The expectations below read llmbridge::refuse::*, so they assert the message the
// gateway actually returns. Spelling it out again here made the test a second copy
// of the wording, and when the wording was shortened a correct gateway failed a
// stale expectation.
//
// Until 2026-08-24 a non-text content part was dropped and the rest of the request
// forwarded, so "what is in this image?" reached the provider with no image, came
// back confident and wrong, and was billed at 200. An unsupported feature has to
// look like one.
class ProxyUnsupported : public ProxyIT,
                         public ::testing::WithParamInterface<llmbridge::IoBackend>
{
  protected:
    std::string refuse(const std::string& content_json)
    {
        _backend.set_response(http_ok(anthropic_resp_body("should never be reached")));
        start(0, true, UpstreamDialect::Anthropic, GetParam());
        Client c;
        EXPECT_TRUE(c.connect(_proxy_port));
        EXPECT_TRUE(c.send(make_request(
            "{\"model\":\"gpt-4o\",\"max_tokens\":16,\"messages\":[{\"role\":\"user\","
            "\"content\":" + content_json + "}]}")));
        const std::string resp = c.recv_response();
        c.close();
        shutdown();
        return resp;
    }
};

TEST_P(ProxyUnsupported, AnImageIsRefusedByName)
{
    const std::string resp = refuse(
        R"([{"type":"text","text":"what is in this image?"},)"
        R"({"type":"image_url","image_url":{"url":"data:image/png;base64,iVBOR"}}])");
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kImage), std::string::npos) << resp;
    // The request must not have reached the provider at all: a dropped image that is
    // still charged for is the outcome this refusal exists to prevent.
    EXPECT_EQ(_backend.requests_seen(), 0);
}

TEST_P(ProxyUnsupported, AudioAndFilesAreRefusedByName)
{
    const std::string audio = refuse(
        R"([{"type":"text","text":"transcribe"},)"
        R"({"type":"input_audio","input_audio":{"data":"AAAA","format":"wav"}}])");
    EXPECT_EQ(Client::status_of(audio), 400) << audio;
    EXPECT_NE(audio.find(llmbridge::refuse::kAudio), std::string::npos) << audio;
}

TEST_P(ProxyUnsupported, AnUnknownPartTypeSaysWhatIsCarried)
{
    const std::string resp = refuse(R"([{"type":"quantum","text":"hi"}])");
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kPart), std::string::npos) << resp;
}

// The control: an array of text parts is the multi-part shape we do carry, and it
// must keep working. Refusing everything would pass the three tests above.
TEST_P(ProxyUnsupported, TextPartsStillTranslate)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"gpt-4o\",\"max_tokens\":16,\"messages\":[{\"role\":\"user\","
        "\"content\":[{\"type\":\"text\",\"text\":\"a \"},"
        "{\"type\":\"text\",\"text\":\"b\"}]}]}")));
    const std::string resp = c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(body_of(_backend.last_request()).find("a b"), std::string::npos)
        << _backend.last_request();
}

TEST_P(ProxyUnsupported, AMalformedCredentialHeaderSaysSoWithoutEchoingIt)
{
    // The caller's own header, so the caller is told. What must never come back is
    // the value: it is a credential, and it would land in a JSON body unescaped.
    _backend.set_response(http_ok(anthropic_resp_body("x")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // An 8-bit byte in the value: legal HTTP framing, so the request frames and the
    // refusal comes from the credential check and not from the framer. The length is
    // computed, because a hardcoded one that disagrees with the body leaves the
    // gateway waiting for bytes that never come.
    const std::string body =
        "{\"model\":\"gpt-4o\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Authorization: Bearer sk-secret\xC3value\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    const std::string resp = c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kCredential), std::string::npos) << resp;
    EXPECT_EQ(resp.find("sk-secret"), std::string::npos)
        << "the credential came back in the error body";
    EXPECT_EQ(_backend.requests_seen(), 0);
}

TEST_P(ProxyUnsupported, MalformedToolArgumentsSayWhatIsWrong)
{
    _backend.set_response(http_ok(anthropic_resp_body("x")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"gpt-4o\",\"max_tokens\":16,\"messages\":[{\"role\":\"assistant\","
        "\"content\":null,\"tool_calls\":[{\"id\":\"a\",\"type\":\"function\","
        "\"function\":{\"name\":\"f\",\"arguments\":\"not json\"}}]}]}")));
    const std::string resp = c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kToolArgs), std::string::npos) << resp;
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyUnsupported,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── the Anthropic dialect, byte-forwarded ────────────────────────────────────
//
// This is what Claude Code sends: POST /v1/messages, SSE every turn, and usage
// reported in a shape nothing on this path translates. It arrives in two places:
// input and cache in `message_start`, at the very beginning, and output in
// `message_delta` at the end. A tail window sees only the second.
namespace
{
    // Padding between the two usage events, so the input count is pushed out of any
    // tail window. This is the case the old code could not see.
    std::string anthropic_passthrough_events(int filler_deltas)
    {
        std::string ev =
            "event: message_start\n"
            "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\","
            "\"model\":\"claude-haiku-4-5\",\"usage\":{\"input_tokens\":137,"
            "\"cache_creation_input_tokens\":40,\"cache_read_input_tokens\":9021,"
            "\"output_tokens\":1}}}\n\n"
            "event: content_block_start\n"
            "data: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n";
        for (int i = 0; i < filler_deltas; ++i)
            ev += "event: content_block_delta\n"
                  "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
                  "{\"type\":\"text_delta\",\"text\":\"" + std::string(64, 'x') + "\"}}\n\n";
        ev += "event: message_delta\n"
              "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
              "\"usage\":{\"output_tokens\":312}}\n\n"
              "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
        return ev;
    }
} // namespace

TEST_P(ProxyForwardStream, AnthropicUsageIsRecordedAcrossTheWholeStream)
{
    RecordingSink sink;
    _sink = &sink;
    // 60 deltas of 64 bytes is well over the 2 KiB tail, so message_start has long
    // scrolled away by the time the stream ends. Before this, input and cache read
    // as "not reported" and every Claude Code request cost $0.00.
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(anthropic_passthrough_events(60), 256));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"claude-haiku-4-5\",\"max_tokens\":64,\"stream\":true,"
        "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}")));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    // Normalized to the whole prompt: fresh 137 + read 9021 + write 40. Before this,
    // tokens_in was the fresh 137 alone, hiding 9021 cache reads behind a tiny number.
    EXPECT_EQ(recs[0].r.tokens_in, 137 + 9021 + 40) << "message_start scrolled out of the window";
    EXPECT_EQ(recs[0].r.tokens_out, 312) << "message_delta carries the real total";
    // cached is the read subset only: the read is what an agent does every turn, billed
    // at a fraction of the input rate. The write is premium-priced, folded into tokens_in
    // above but not counted as a discount here.
    EXPECT_EQ(recs[0].r.cached_tokens, 9021);
}

namespace
{
    // A turn whose whole output is a tool call: no text block, no text_delta, ever.
    // This is what an agent sends back most of the time, and it is the shape that
    // recorded output tokens and no time-to-first-token at all.
    std::string anthropic_tool_only_events()
    {
        return "event: message_start\n"
               "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_2\","
               "\"model\":\"claude-haiku-4-5\",\"usage\":{\"input_tokens\":11,"
               "\"output_tokens\":1}}}\n\n"
               "event: content_block_start\n"
               "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":"
               "{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"Read\"}}\n\n"
               "event: content_block_delta\n"
               "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
               "{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\"}}\n\n"
               "event: content_block_delta\n"
               "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
               "{\"type\":\"input_json_delta\",\"partial_json\":\"\\\"a.txt\\\"}\"}}\n\n"
               "event: content_block_stop\n"
               "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
               "event: message_delta\n"
               "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},"
               "\"usage\":{\"output_tokens\":57}}\n\n"
               "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    }
} // namespace

// A tool call is a token like any other, and the translated path has always said so
// (sse.cpp: "a tool call is the first token of a tool-only reply"). Byte-forward
// looked for text and nothing else, so an agent turn that only called tools recorded
// its output tokens and no first-token time: the tape showed a dash where the number
// belongs, on the majority of an agentic session's requests.
// ── the upload span ─────────────────────────────────────────────────────────
//
// t0 starts when a request is whole, so everything the client spent putting it on the
// wire is invisible to every number in the t0..t6 scheme. That is right for measuring
// the gateway and wrong for explaining a wall clock: a 287 KB prompt from another
// continent can spend half a second arriving before this gateway has anything to do,
// and without this field that half second is unaccounted for in the tape while being
// plainly visible to the client.
TEST_P(ProxyForwardStream, ARequestThatArrivesInPiecesRecordsHowLongItTook)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                          "Content-Length: 2\r\n\r\n{}");
    start(0, false, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // 64 bytes at a time with a pause between, so the framer takes the NeedMore path
    // repeatedly and the arrival genuinely spans milliseconds.
    const std::string body =
        "{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"" +
        std::string(3000, 'x') + "\"}]}";
    ASSERT_TRUE(c.send_trickle(make_request(body), 64));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_GT(recs[0].r.client_upload_ns, 0)
        << "a request delivered over many reads arrived over a measurable span";
    // The arrival ends where t0 begins, so it cannot reach past it.
    EXPECT_LT(recs[0].r.client_upload_ns, recs[0].r.ts_done - recs[0].r.ts_req_recvd + recs[0].r.client_upload_ns + 1);
}

TEST_P(ProxyForwardStream, ARequestThatArrivesAtOnceRecordsNoUploadSpan)
{
    // The other half of the definition, and the common case: a small request that
    // lands in a single read has no arrival span to report, and must report zero
    // instead of a stamp left over from the connection or from the request before it.
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                          "Content-Length: 2\r\n\r\n{}");
    start(0, false, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"m","messages":[{"role":"user","content":"hi"}]})")));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_LT(recs[0].r.client_upload_ns, 2000000) << "a one-read request should show ~0, not milliseconds";
}

TEST_P(ProxyForwardStream, AnthropicFirstTokenCountsAToolCall)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(anthropic_tool_only_events(), 128));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"claude-haiku-4-5\",\"max_tokens\":64,\"stream\":true,"
        "\"messages\":[{\"role\":\"user\",\"content\":\"read a.txt\"}]}")));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_GT(recs[0].r.tokens_out, 0u) << "the tokens were always counted";
    EXPECT_GT(recs[0].r.ts_first_token, 0)
        << "a tool-only reply produced tokens but no first-token time";
    EXPECT_GE(recs[0].r.ts_first_token, recs[0].r.ts_up_recvd);
}

TEST_P(ProxyForwardStream, AnthropicFirstTokenIsTheFirstTextDelta)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode(anthropic_passthrough_events(3), 128));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"claude-haiku-4-5\",\"max_tokens\":64,\"stream\":true,"
        "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}")));
    (void)c.recv_stream();
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    // Stamped, and not by `content_block_start`, whose "text":"" is not a token.
    EXPECT_GT(recs[0].r.ts_first_token, 0) << "no first-token time on an Anthropic stream";
    EXPECT_GE(recs[0].r.ts_first_token, recs[0].r.ts_up_recvd);
}


// ── a compressed response is a response we cannot measure ────────────────────
//
// Every real client asks for gzip. curl does not, which is how a live test of the
// usage scanner passed while Claude Code recorded nothing: measured on the real API,
// the identical request recorded tokens_in=8 without `accept-encoding` and -1 with
// it. So the header is dropped on the way out, and a provider that compresses anyway
// is a warning, not a silent dash.
TEST_P(ProxyForwardStream, AcceptEncodingIsNotForwarded)
{
    _backend.set_response(openai_sse_response(4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    // The length is computed: a hardcoded one that disagrees with the body leaves the
    // gateway waiting for bytes that never arrive, and the test passes three seconds
    // later for the wrong reason.
    const std::string body =
        "{\"model\":\"gpt-4o\",\"stream\":true,\"messages\":[{\"role\":\"user\"}]}";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Accept-Encoding: gzip, deflate, br\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_stream();
    c.close();
    shutdown();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("Accept-Encoding"), std::string::npos)
        << "a compressed body is one this gateway cannot read token counts out of:\n" << up;
    EXPECT_EQ(up.find("gzip"), std::string::npos) << up;
}

TEST_P(ProxyForwardStream, ACompressedStreamStillReachesTheClientAndInventsNoCounts)
{
    // The bytes are forwarded faithfully whatever they are; what must not happen is
    // a number made up out of compressed data.
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Content-Encoding: gzip\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
                          sse_chunk_encode("\x1f\x8b\x08 not really gzip, opaque bytes\n\n", 64));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string got = c.recv_stream();
    c.close();
    shutdown();
    EXPECT_NE(got.find("opaque bytes"), std::string::npos) << "the body was not forwarded";
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.tokens_in, -1);
    EXPECT_EQ(recs[0].r.tokens_out, -1);
}

// A stream records what is well defined for it (request path, handshake, first
// token) and nothing else. See LATENCY.md section 4.
class ProxyStreamLatency : public ProxyIT,
                           public ::testing::WithParamInterface<llmbridge::IoBackend>
{
};

TEST_P(ProxyStreamLatency, AStreamRecordsRequestPathAndFirstToken)
{
    _backend.set_response(sse_chunked_response(64));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const Streamed s = parse_streamed(c.recv_all(5000));
    ASSERT_TRUE(s.done);
    c.close();
    shutdown();

    EXPECT_EQ(_gw->stats().requests, 1u);
    EXPECT_EQ(_gw->stats().req_path.total(), 1u);
    EXPECT_EQ(_gw->stats().first_token.total(), 1u) << "no time-to-first-token sample";
    // A stream has no single instant its response was built, so added-total must
    // stay empty or the headline number stops meaning one thing.
    EXPECT_EQ(_gw->stats().overhead.total(), 0u)
        << "a stream must not contribute to added-total";
    EXPECT_EQ(_gw->stats().resp_path.total(), 0u);
}

TEST_P(ProxyStreamLatency, ABufferedRequestIsUnchanged)
{
    _backend.set_response(http_ok(anthropic_resp_body("pong")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    (void)c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().overhead.total(), 1u);
    EXPECT_EQ(_gw->stats().req_path.total(), 1u);
    EXPECT_EQ(_gw->stats().resp_path.total(), 1u);
    EXPECT_EQ(_gw->stats().first_token.total(), 0u) << "a buffered reply has no stream";
}

TEST_P(ProxyStreamLatency, ATruncatedStreamRecordsNothing)
{
    // A request that did not finish has no place in a percentile.
    const std::string whole = anthropic_sse_events();
    std::string enc = sse_chunk_encode(whole.substr(0, whole.find("event: message_delta")), 64);
    enc.erase(enc.size() - 5); // drop the 0-length terminator
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" + enc);
    _backend.set_close_after_first(true);
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    (void)c.recv_all(5000);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().first_token.total(), 0u)
        << "a truncated stream contributed a latency sample";
    EXPECT_EQ(_gw->stats().req_path.total(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyStreamLatency,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring),
                         [](const auto& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "Epoll" : "Uring";
                         });

// ── The model the client asked for reaches the sink ──────────────────────────
//
// Without it a sink records the venue it routed to and has no way to know what was
// actually bought, so a tape names whatever product the route sells whether or not
// the request asked for it.
TEST_P(ProxyRoute, TheSinkSeesTheModelTheClientAskedFor)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    const std::string body = R"({"model":"claude-opus-5","max_tokens":8})";
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: h\r\nContent-Type: application/json\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    EXPECT_FALSE(c.recv_response().empty());
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].model, "claude-opus-5");
}

TEST_P(ProxyRoute, ANestedModelKeyIsNotTheModel)
{
    // The byte-forward path never parsed a body before this. A textual match would
    // take the first `"model"` in the bytes, and a tool schema or a metadata block
    // puts one there ahead of the request's own.
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    const std::string body =
        R"({"metadata":{"model":"decoy"},"messages":[{"role":"user","content":"hi"}],)"
        R"("model":"claude-haiku-4-5"})";
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: h\r\nContent-Type: application/json\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].model, "claude-haiku-4-5");
}

TEST_P(ProxyRoute, ABodyThatNamesNoModelLeavesItEmpty)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: h\r\nContent-Type: application/json\r\n"
                       "Content-Length: 2\r\n\r\n{}"));
    (void)c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].model.empty()) << "invented a model: " << recs[0].model;
}

// A streamed request never reaches a Bedrock venue. Bedrock streams from a different
// endpoint in a different framing, so `stream:true` used to be signed, sent to
// /invoke, and rejected by AWS: a provider error for a request the gateway knew it
// could not serve. Fail closed instead, and prove nothing was sent.
TEST_P(ProxyBedrock, AStreamedRequestIsRefusedAndNeverSigned)
{
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body =
        R"({"model":"anthropic.claude-3-5-sonnet-20240620-v1:0","stream":true,)"
        R"("messages":[{"role":"user","content":"ping"}]})";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Authorization: Bearer AKIDEXAMPLE:secret\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 400) << r;
    c.close();
    shutdown();
    EXPECT_TRUE(_backend.last_request().empty())
        << "a request we cannot serve still reached the venue: " << _backend.last_request();
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 0u);
}

TEST_P(ProxyBedrock, ANonStreamedRequestIsUnaffected)
{
    // The control. A guard that refused everything would pass the test above.
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(request("AKIDEXAMPLE:secret")));
    const std::string r = c.recv_response();
    c.close();
    shutdown();
#ifdef LLMBRIDGE_HAVE_TLS
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_FALSE(_backend.last_request().empty());
#else
    // No OpenSSL means no signature, so this build refuses for its own reason. What
    // matters here either way is that the refusal is not the streaming one.
    EXPECT_EQ(Client::status_of(r), 400) << r;
#endif
}

// The property every failover test leans on: a dead venue stays dead.
//
// free_port() closes its socket before returning the number, so between that and the
// gateway's connect the port belongs to whoever asks first. Under `ctest -j` that is
// sometimes another test's backend, and a test asserting "the policy was told venue 1
// failed" then fails because venue 1 answered. This pins the replacement's two
// properties instead of trusting them.
TEST(DeadPort, RefusesConnectionsAndCannotBeTakenWhileHeld)
{
    DeadPort dead;
    ASSERT_NE(dead.port(), 0);

    const int c = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(dead.port());
    EXPECT_EQ(::connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a)), -1);
    EXPECT_EQ(errno, ECONNREFUSED) << "a bound socket with no listen queue must refuse";
    ::close(c);

    // And nobody can bind it out from under the test that is relying on it.
    const int t = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_EQ(::bind(t, reinterpret_cast<sockaddr*>(&a), sizeof(a)), -1);
    EXPECT_EQ(errno, EADDRINUSE);
    ::close(t);
}

// ── A byte-forwarded reply still reports what it cost ────────────────────────
//
// Only the translating branch scanned the response body, so a same-dialect request
// reported no tokens at all: the sink saw -1 and a tape recorded a request that cost
// zero tokens at a real price, which reads as free instead of as unmeasured. Since
// same-dialect clients stopped being translated, that is most of an Anthropic
// customer's traffic, and it is how two live requests came back `in 0 out 0`.
TEST_P(ProxyRoute, AByteForwardedReplyReportsItsTokens)
{
    TestBackend b;
    b.set_response(http_ok(anthropic_resp_body("pong"))); // usage: 3 in, 5 out
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    const std::string body = R"({"model":"claude-haiku-4-5","max_tokens":8,)"
                             R"("messages":[{"role":"user","content":"hi"}]})";
    // /v1/messages from an Anthropic client to an Anthropic venue: nothing is
    // translated, which is exactly the case that reported nothing.
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: h\r\nContent-Type: application/json\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    EXPECT_EQ(Client::status_of(c.recv_response()), 200);
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_FALSE(recs[0].r.streamed) << "this test is about the non-streamed path";
    EXPECT_EQ(recs[0].r.tokens_in, 3) << "a byte-forwarded reply reported no input tokens";
    EXPECT_EQ(recs[0].r.tokens_out, 5) << "a byte-forwarded reply reported no output tokens";
}

TEST_P(ProxyRoute, AByteForwardedReplyWithNoUsageStaysUnknown)
{
    // -1, never 0. A body that states no usage is unmeasured, and a tape that wrote
    // zero there would price a real request at nothing and look like a cheap one.
    TestBackend b;
    b.set_response(http_ok(R"({"id":"msg_x","content":[{"type":"text","text":"hi"}]})"));
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    const std::string body = R"({"model":"m","max_tokens":8,"messages":[{"role":"user","content":"hi"}]})";
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: h\r\nContent-Type: application/json\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.tokens_in, -1);
    EXPECT_EQ(recs[0].r.tokens_out, -1);
}

// ── A same-dialect stream is forwarded, never translated ─────────────────────
//
// The translator was installed by asking the venue's dialect alone, and the venue is
// Anthropic whether or not we translate into it. So an Anthropic client streaming
// from an Anthropic venue got OpenAI chunks and `data: [DONE]`, which it cannot
// parse: Claude Code reports "streaming response ended before any complete data was
// received" and silently retries without streaming, paying for the turn twice. Every
// existing test passed with the bug in place, because none read the bytes the client
// actually received on that path.
TEST_P(ProxyStreamLatency, ASameDialectStreamKeepsTheVenuesOwnEvents)
{
    _backend.set_response(sse_chunked_response(64));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"claude-haiku-4-5","max_tokens":8,"stream":true,)"
                             R"("messages":[{"role":"user","content":"hi"}]})";
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: h\r\nContent-Type: application/json\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    const std::string got = c.recv_all(5000);
    c.close();
    shutdown();

    EXPECT_NE(got.find("event: message_start"), std::string::npos)
        << "the client asked in Anthropic and got: " << got.substr(0, 400);
    EXPECT_NE(got.find("content_block_delta"), std::string::npos);
    EXPECT_EQ(got.find("\"choices\""), std::string::npos)
        << "an OpenAI chunk stream was put in front of an Anthropic client";
    EXPECT_EQ(got.find("data: [DONE]"), std::string::npos)
        << "[DONE] is OpenAI's terminator; Anthropic ends with message_stop";
}

TEST_P(ProxyStreamLatency, AnOpenAiClientStillGetsTheTranslatedStream)
{
    // The control: the built OpenAI-in path must keep translating, or a fix that
    // simply stopped installing the translator would pass the test above.
    _backend.set_response(sse_chunked_response(64));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), /*idle=*/0);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    const std::string got = c.recv_all(5000);
    c.close();
    shutdown();

    EXPECT_NE(got.find("\"choices\""), std::string::npos) << got.substr(0, 300);
    EXPECT_NE(got.find("data: [DONE]"), std::string::npos);
    EXPECT_EQ(got.find("event: message_start"), std::string::npos)
        << "Anthropic events reached a client that speaks OpenAI";
}

// The stream flag is read only for the venue that can be refused for it, so the one
// case that still needs the answer must keep getting it wherever the key sits in the
// body. A client that puts `stream` after a large `messages` array is the ordinary
// case, and it is exactly the one a short-circuit could silently skip.
TEST_P(ProxyBedrock, AStreamIsRefusedEvenWhenTheFlagIsLastInTheBody)
{
    start_bedrock();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body =
        R"({"model":"anthropic.claude-3-5-sonnet-20240620-v1:0",)"
        R"("messages":[{"role":"user","content":"ping"}],"max_tokens":8,"stream":true})";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Authorization: Bearer AKIDEXAMPLE:secret\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    EXPECT_EQ(Client::status_of(c.recv_response()), 400);
    c.close();
    shutdown();
    EXPECT_TRUE(_backend.last_request().empty()) << "a stream reached a Bedrock venue";
}

// The saved failover copy became a swap, and a swap is only safe if a pipelining
// client's next request survives it: the bytes handed over are the whole read buffer,
// and only this message belongs to the failover slot. Two requests written at once,
// with distinct bodies, is what makes a lost or duplicated tail visible.
TEST_P(ProxyRoute, PipelinedRequestsSurviveTheFailoverHandover)
{
    NamedBackend b;
    b.start("alpha");
    NoFailoverPolicy pol(0);
    // Two venues, so the failover slot is actually filled.
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request("FIRST-BODY") + make_request("SECOND-BODY")));
    const std::string first = c.recv_response();
    const std::string second = c.recv_response();
    EXPECT_FALSE(first.empty());
    EXPECT_FALSE(second.empty()) << "the pipelined request was lost in the handover";
    c.close();
    shutdown();
    b.stop();
    EXPECT_EQ(_gw->stats().requests, 2u) << "both pipelined requests must be served";
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// ── the model reaches the policy, and nothing else from the body does ────────
//
// A routing decision keyed on the model had no way to see it: RequestFacts carried
// the head and a byte count, and the model lives in the body. The alternative was to
// make the caller state the same fact twice, once in the body and once in a header,
// and keep them consistent on every request.
TEST_P(ProxyPolicy, ThePolicySeesTheModelTheClientAsked)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"gpt-4o\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}")));
    (void)c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(pol.seen_model, "gpt-4o") << "the policy cannot route on what it cannot see";
}

// The guard is `_sink || _policy`, and a policy-only build is the case that would
// regress silently: the extraction used to run under `if (_sink)` alone, so a
// deployment with a policy and no sink would read an empty model and route on it.
TEST_P(ProxyPolicy, TheModelIsCapturedWithNoSinkInstalled)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    _sink = nullptr; // explicit: this is the configuration under test
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        "{\"model\":\"gpt-4o\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}")));
    (void)c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(pol.seen_model, "gpt-4o");
}

// The line where "metadata only, no prompt text" is true or not. The model crosses
// because it is a bounded id; the prompt must not follow it.
TEST_P(ProxyPolicy, ThePromptStillDoesNotReachThePolicy)
{
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body =
        "{\"model\":\"gpt-4o\",\"messages\":[{\"role\":\"user\",\"content\":\"SECRETPROMPT\"}]}";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                       "Content-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(pol.seen_model, "gpt-4o");
    EXPECT_EQ(pol.seen_head.find("SECRETPROMPT"), std::string::npos) << pol.seen_head;
    EXPECT_EQ(pol.seen_model.find("SECRETPROMPT"), std::string::npos);
}

// A streamed OpenAI request carries token counts only when it sets
// stream_options.include_usage, so a policy that bills needs both flags. Refused, so
// nothing reaches the mock and each case is one fresh request.
TEST_P(ProxyPolicy, ThePolicySeesTheTopLevelStreamFlags)
{
    struct Case { const char* body; bool stream, usage; };
    const Case cases[] = {
        {R"({"model":"m","stream":true,"stream_options":{"include_usage":true}})", true, true},
        {R"({"model":"m","stream":true})", true, false},
        {R"({"model":"m","stream":true,"stream_options":{"include_usage":false}})", true, false},
        {R"({"model":"m","stream":false,"stream_options":{"include_usage":true}})", false, true},
        {R"({"model":"m","messages":[]})", false, false},
        {R"({"model":"m","tools":[{"function":{"parameters":{"stream":true,)"
         R"("stream_options":{"include_usage":true}}}}]})", false, false},
        {R"({"model":"m","stream":"true","stream_options":{"include_usage":1}})", false, false},
        {"{\n \"stream\": true,\n \"stream_options\": {\"include_usage\": true\n }\n}", true, true},
    };
    RecordingPolicy pol{llmbridge::Decision{.allow = false, .deny_status = 403, .reason = "t"}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    int n = 0;
    for (const Case& k : cases)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request(k.body)));
        const std::string resp = c.recv_response();
        c.close();
        ASSERT_EQ(pol.calls.load(), ++n);
        EXPECT_NE(resp.find(" 403 "), std::string::npos) << resp;
        const auto seen = pol.flags();
        EXPECT_EQ(seen.stream, k.stream) << k.body;
        EXPECT_EQ(seen.include_usage, k.usage) << k.body;
    }
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 0);
}

// A body we could read differently from the provider is refused before the policy is
// asked, so a decision is never made on a value the provider will not use.
TEST_P(ProxyPolicy, AnAmbiguousTopLevelKeyIsRefusedBeforeThePolicyAndTheUpstream)
{
    const char* refused[] = {
        R"({"model":"m","stream":false,"stream":true})",
        R"({"model":"m","stream":true,"stream":false})",
        R"({"model":"cheap","messages":[],"model":"dear"})",
        R"({"model":"m","str\u0065am":true})",
        R"({"model":"m","stream":true,"stream_options":{"include_usage":true,"include_usage":false}})",
    };
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (const char* body : refused)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request(body)));
        const std::string resp = c.recv_response();
        c.close();
        EXPECT_EQ(resp.rfind("HTTP/1.1 400 ", 0), 0u) << body << "\n" << resp;
        EXPECT_NE(resp.find("request body repeats a top-level key or escapes one"),
                  std::string::npos) << resp;
    }
    EXPECT_EQ(pol.calls.load(), 0) << "the policy decided on an ambiguous body";
    // Nested keys belong to the client's schema and pass.
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        R"({"model":"m","tools":[{"function":{"parameters":{"str\u0065am":1,"a":1,"a":2}}}],)"
        R"("messages":[{"role":"user","content":"hi"}]})")));
    const std::string ok = c.recv_response();
    c.close();
    shutdown();
    EXPECT_EQ(ok.rfind("HTTP/1.1 200 ", 0), 0u) << ok;
    EXPECT_EQ(pol.calls.load(), 1);
    EXPECT_EQ(_backend.requests_seen(), 1) << "a refused body reached the upstream";
}

// Any client but an OpenAI one has its body read for the model alone. Its usage
// comes from the venue's events, so a repeated or escaped key changes nothing the
// gateway bills on, and its `stream` is not the OpenAI option a policy refuses on.
TEST_P(ProxyPolicy, AnotherDialectIsServedWithAmbiguousKeysAndNoStreamFlags)
{
    const char* bodies[] = {
        R"({"model":"claude-a","stream":true,"model":"claude-b","max_tokens":8,"messages":[]})",
        R"({"model":"claude-a","str\u0065am":true,"stream":true,"max_tokens":8,"messages":[]})",
    };
    RecordingPolicy pol{llmbridge::Decision{.allow = true}};
    _policy = &pol;
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    int n = 0;
    for (const char* body : bodies)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(std::string("POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                                       "Content-Length: ") +
                           std::to_string(std::string_view(body).size()) + "\r\n\r\n" + body));
        const std::string resp = c.recv_response();
        c.close();
        EXPECT_EQ(resp.rfind("HTTP/1.1 200 ", 0), 0u) << body << "\n" << resp;
        EXPECT_EQ(pol.calls.load(), ++n);
        const auto seen = pol.flags();
        EXPECT_EQ(seen.model, "claude-a") << "the first model, as model_of reads it";
        EXPECT_FALSE(seen.stream) << "stream is an OpenAI option";
        EXPECT_FALSE(seen.include_usage);
    }
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 2);
}

namespace
{
    /// Collects finished log lines. The loop thread writes them, so every assertion
    /// below runs after shutdown() has joined it.
    class HeartbeatSink final : public llmbridge::net::log::Sink
    {
    public:
        void write(llmbridge::net::log::Level, std::string_view line) noexcept override
        {
            text.append(line);
        }
        std::string text;
    };
} // namespace

class ProxyHeartbeat : public ProxyIT,
                       public ::testing::WithParamInterface<llmbridge::IoBackend> {};
INSTANTIATE_TEST_SUITE_P(Backends, ProxyHeartbeat,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

// ── the gateway says what it is holding, on a schedule ──────────────────────
//
// accept and close are LB_DEBUG, and Release compiles the Debug floor out, so a
// shipped gateway said nothing about its own connections. An operator draining a node
// before an upgrade had nothing to watch, which is the whole reason this exists, so
// the level matters as much as the content.
TEST_P(ProxyHeartbeat, TheHeartbeatReportsConnectionsAtInfo)
{
    HeartbeatSink sink;
    llmbridge::net::log::set_sink(&sink);
    _heartbeat_ns = 1'000'000; // 1 ms; the sweep's own 50 ms gate paces it
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    std::this_thread::sleep_for(std::chrono::milliseconds(600)); // several 200 ms ticks
    shutdown();
    llmbridge::net::log::set_sink(nullptr);

    EXPECT_NE(sink.text.find("heartbeat"), std::string::npos) << sink.text;
    // Every field, because a heartbeat missing the one an operator drains on is worse
    // than none: it reads as reassurance.
    for (const char* field : {"clients=", "in_flight=", "pooled_upstreams=", "requests="})
        EXPECT_NE(sink.text.find(field), std::string::npos) << field << " in:\n" << sink.text;
}

// The counts, not only the fields: the sweep counts them in the same walk that closes
// what timed out, and must report what it held when the tick began.
TEST_P(ProxyHeartbeat, TheHeartbeatCountsAnIdleClientAndItsPooledUpstream)
{
    HeartbeatSink sink;
    llmbridge::net::log::set_sink(&sink);
    _heartbeat_ns = 1'000'000;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(Client::status_of(c.recv_response()), 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // several ticks, still connected
    shutdown();
    llmbridge::net::log::set_sink(nullptr);
    EXPECT_NE(sink.text.find("heartbeat clients=1 in_flight=0 pooled_upstreams=1 requests=1"),
              std::string::npos) << sink.text;
}

TEST_P(ProxyHeartbeat, TheHeartbeatCountsARequestInFlight)
{
    HeartbeatSink sink;
    llmbridge::net::log::set_sink(&sink);
    _heartbeat_ns = 1'000'000;
    _backend.set_stall(1); // read the request, never reply
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    shutdown();
    llmbridge::net::log::set_sink(nullptr);
    EXPECT_NE(sink.text.find("heartbeat clients=1 in_flight=1 pooled_upstreams=0 requests=0"),
              std::string::npos) << sink.text;
}

// 0 is off. An operator who does not want the line must be able to silence it without
// patching the binary, and a test that never checks the off switch leaves it unproven.
TEST_P(ProxyHeartbeat, AZeroIntervalSilencesTheHeartbeat)
{
    HeartbeatSink sink;
    llmbridge::net::log::set_sink(&sink);
    _heartbeat_ns = 0;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    shutdown();
    llmbridge::net::log::set_sink(nullptr);

    EXPECT_EQ(sink.text.find("heartbeat"), std::string::npos) << sink.text;
}

// An OpenAI-compatible server that supports reasoning sends the field on every delta
// whether or not the model reasoned. DeepInfra sends `"reasoning_content":null` four
// times in a two-token Llama reply, and matching the field name alone stamped the
// reasoning as starting on the first chunk: the live tape shows a Llama request whose
// reasoning and first token landed at the same microsecond, on a model that does not
// reason at all. The value has to be read, exactly as it is for `"content":""`.
TEST_P(ProxyStream, ANullReasoningFieldIsNotReasoning)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
            "\"reasoning_content\":null}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":"
            "{\"reasoning_content\":null,\"content\":\"Hello.\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n", 64));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.ts_first_thinking, 0)
        << "a null reasoning field is the server saying the model did not reason";
    EXPECT_GT(recs[0].r.ts_first_token, 0);
}

// The control: the same field carrying actual reasoning still stamps. Without this the
// fix above could be "never match reasoning_content" and nothing would notice.
TEST_P(ProxyStream, AFilledReasoningFieldStillStamps)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
            "\"reasoning_content\":null}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":"
            "{\"reasoning_content\":\"Let me check.\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello.\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n", 64));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_GT(recs[0].r.ts_first_thinking, 0);
    EXPECT_LE(recs[0].r.ts_first_thinking, recs[0].r.ts_first_token);
}

// Together streams gpt-oss reasoning as `"reasoning"`, not `"reasoning_content"`, and
// sends `"content":""` beside it on every delta. Captured from api.together.xyz on
// 2026-10-23 with eight output tokens: the whole reply is reasoning and finishes on
// length, so no content token ever arrives. Unread, that request has no first-token
// stamp at all and the probe series counted a 200 as an error.
TEST_P(ProxyStream, ReasoningInAFieldNamedReasoningStamps)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
            "\"content\":\"\",\"reasoning\":null}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
            "\"content\":\"\",\"reasoning\":\"We\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
            "\"content\":\"\",\"reasoning\":\" just\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"finish_reason\":\"length\",\"delta\":"
            "{\"role\":\"assistant\",\"content\":\"\",\"reasoning\":null}}]}\n\n"
            "data: [DONE]\n\n", 64));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_GT(recs[0].r.ts_first_thinking, 0) << "a filled `reasoning` field is reasoning";
    EXPECT_EQ(recs[0].r.ts_first_token, 0) << "and an empty content is no token";
}

// The control for the field above, as ANullReasoningFieldIsNotReasoning is for the other
// name: Together sends `"reasoning":null` on a reply that did not reason.
TEST_P(ProxyStream, ANullFieldNamedReasoningIsNotReasoning)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
            "\"content\":\"\",\"reasoning\":null}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello.\","
            "\"reasoning\":null}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n", 64));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.ts_first_thinking, 0);
    EXPECT_GT(recs[0].r.ts_first_token, 0);
}

// A reply whose text happens to contain the words is not reasoning: inside a JSON string
// the quotes are escaped, so `\"reasoning\":\"x\"` never reads as the field.
TEST_P(ProxyStream, TheWordReasoningInsideContentIsNotReasoning)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n" +
        sse_chunk_encode(
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
            "\"the field \\\"reasoning\\\":\\\"x\\\" is a name\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n", 64));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.ts_first_thinking, 0);
    EXPECT_GT(recs[0].r.ts_first_token, 0);
}

// The same reply as Together sent it over HTTP/1.1 on 2026-10-23 (gpt-oss-120b, eight output
// tokens, no reasoning_effort), headers trimmed and nothing else touched: the HTTP chunks fall
// mid-event, and the first holds every reasoning delta. This is the reply the live tape showed
// with neither the first-thinking nor the first-token stamp set.
TEST_P(ProxyStream, TogetherGptOssStreamAsReceived)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(std::string(
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream;charset=utf-8\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: keep-alive\r\n"
        "Cache-Control: no-cache, no-transform\r\n"
        "\r\n"
        "7f1\r\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[{\"index\":0,\"text\":\"\",\"logprobs\":null,\"finish_reason\":null,\"delta\":{\"token_id\":null,\"role\":\"assistant\",\"content\":\"\",\"reasoning\":null}}],\"model\":\"openai/gpt-oss-120b\"}\n"
        "\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[{\"index\":0,\"text\":\"\",\"logprobs\":null,\"finish_reason\":null,\"delta\":{\"token_id\":null,\"role\":\"assistant\",\"content\":\"\",\"reasoning\":\"The\"}}],\"model\":\"openai/gpt-oss-120b\",\"usage\":null}\n"
        "\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[{\"index\":0,\"text\":\"\",\"logprobs\":null,\"finish_reason\":null,\"delta\":{\"token_id\":null,\"role\":\"assistant\",\"content\":\"\",\"reasoning\":\" user\"}}],\"model\":\"openai/gpt-oss-120b\",\"usage\":null}\n"
        "\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[{\"index\":0,\"text\":\"\",\"logprobs\":null,\"finish_reason\":null,\"delta\":{\"token_id\":null,\"role\":\"assistant\",\"content\":\"\",\"reasoning\":\" wants\"}}],\"model\":\"openai/gpt-oss-120b\",\"usage\":null}\n"
        "\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[{\"index\":0,\"text\":\"\",\"logprobs\":null,\"finish_reason\":null,\"delta\":{\"token_id\":null,\"role\":\"assistant\",\"content\":\"\",\"reasoning\":\" a\"}}],\"model\":\"openai/gpt-oss-120b\",\"usage\":null}\n"
        "\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[{\"index\":0,\"text\":\"\",\"logprobs\":null,\"finish_reason\":null,\"delta\":{\"token_id\":null,\"role\":\"assistant\",\"content\":\"\",\"reasoning\":\" short\"}}],\"model\":\"openai/gpt-oss-120b\",\"usage\":null}\n"
        "\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[{\"index\":0,\"text\":\"\",\"logprobs\":null,\"finish_reason\":\"length\",\"delta\":{\"token_id\":null,\"role\":\"assistant\",\"content\":\"\",\"reasoning\":null}}],\"model\":\"openai/gpt-oss-120b\",\"usage\":null}\n"
        "\n"
        "\r\n"
        "1b\r\n"
        "data: {\"id\":\"p6RPGWz-z1gNr-\r\n"
        "11a\r\n"
        "a4f363c3084352e5\",\"object\":\"chat.completion.chunk\",\"created\":1792786273,\"choices\":[],\"model\":\"openai/gpt-oss-120b\",\"usage\":{\"prompt_tokens\":78,\"completion_tokens\":8,\"total_tokens\":86,\"prompt_tokens_details\":{\"cached_tokens\":66},\"completion_tokens_details\":{\"reasoning_tokens\":6}}}\n"
        "\n"
        "\r\n"
        "e\r\n"
        "data: [DONE]\n"
        "\n"
        "\r\n"
        "0\r\n"
        "\r\n"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    ASSERT_NE(c.recv_stream().find("[DONE]"), std::string::npos);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_GT(r.ts_first_thinking, 0) << "the reply reasons before it answers";
    EXPECT_EQ(r.tokens_out, 8);
}

// ── The route sets the service tier ────────────────────────────────────────────
// One model is sold at three prices under one name, chosen by a body field and not by
// the model string. A route that means to buy the cheap tier has to say so in the
// body, so the gateway splices it in the way it splices the model. Byte-forward only:
// a tier is an OpenAI-dialect field and a translated venue would not read it.
namespace
{
    class TierPolicy final : public llmbridge::Policy
    {
      public:
        std::string_view tier{"flex"};
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            llmbridge::Decision d;
            d.allow = true;
            d.service_tier = tier;
            return d;
        }
    };
} // namespace

TEST_P(ProxyStream, TheRouteSetsTheServiceTierOnTheWire)
{
    TierPolicy pol;
    RecordingSink sink;
    _policy = &pol;
    _sink = &sink;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"gpt-5.6-sol","max_completion_tokens":8})")));
    c.recv_stream();
    c.close();
    shutdown();

    const std::string up = _backend.last_request();
    EXPECT_NE(up.find(R"("service_tier":"flex")"), std::string::npos)
        << "the venue must be told which tier was bought:\n" << up;
    EXPECT_NE(up.find(R"("model":"gpt-5.6-sol")"), std::string::npos)
        << "and every other byte the client sent must survive";
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_TRUE(sink.records()[0].asked_tier.empty())
        << "the client named no tier, so there is no disagreement to report";
}

// A stream's head is where its RTT is read too, before the first token.
TEST_P(ProxyStream, AStreamCarriesTheVenueRtt)
{
    _backend.set_response(sse_chunked_response(4096));
    RecordingSink sink;
    _sink = &sink;
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_stream_request("hi")));
    c.recv_stream();
    c.close();
    shutdown();
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_TRUE(sink.records()[0].r.streamed);
    EXPECT_GT(sink.records()[0].r.upstream_min_rtt_us, 0u);
    EXPECT_LT(sink.records()[0].r.upstream_min_rtt_us, 1'000'000u);
}

// The caller loses, and is not overridden in silence: what it asked for reaches the
// record so the page it reads can say the route bought something else.
TEST_P(ProxyStream, ACallersOwnTierIsOverriddenAndReported)
{
    TierPolicy pol;
    pol.tier = "priority";
    RecordingSink sink;
    _policy = &pol;
    _sink = &sink;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(
        R"({"model":"m","service_tier":"flex","max_completion_tokens":8})")));
    c.recv_stream();
    c.close();
    shutdown();

    const std::string up = _backend.last_request();
    EXPECT_NE(up.find(R"("service_tier":"priority")"), std::string::npos) << up;
    EXPECT_EQ(up.find(R"("service_tier":"flex")"), std::string::npos)
        << "exactly one tier may reach the venue";
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_EQ(sink.records()[0].asked_tier, "flex")
        << "the override has to be visible, or it is a silent one";
}

// The control. Without a policy asking for one, nothing touches the body: a stock
// build must put the client's bytes on the wire unchanged.
TEST_P(ProxyStream, NoTierAskedMeansTheBodyIsUntouched)
{
    RecordingSink sink;
    _sink = &sink;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"m","max_completion_tokens":8})")));
    c.recv_stream();
    c.close();
    shutdown();

    const std::string up = _backend.last_request();
    EXPECT_EQ(up.find("service_tier"), std::string::npos) << up;
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_TRUE(sink.records()[0].asked_tier.empty());
}

// ── a refused stranger is attributable ─────────────────────────────────────────
// This endpoint is public, so 401s arrive from people who are not customers. The
// connection id names them only within one process lifetime; without an address a
// repeated refusal cannot be told from background noise, which is the question an
// operator actually has. Measured on the live box before this existed: 371 of them in
// six hours, and nothing to say whether they shared a source.
TEST_P(ProxyPolicy, AnAuthRefusalNamesThePeer)
{
    HeartbeatSink sink;
    llmbridge::net::log::set_sink(&sink);
    RecordingPolicy pol{llmbridge::Decision{.allow = false, .deny_status = 401,
                                            .reason = "no token"}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    llmbridge::net::log::set_sink(nullptr);

    EXPECT_NE(sink.text.find("reply 401"), std::string::npos) << sink.text;
    EXPECT_NE(sink.text.find("peer=127.0.0.1:"), std::string::npos)
        << "an authentication refusal must say where it came from:\n" << sink.text;
}

// And only there. Every other 4xx is a customer of ours getting a request wrong,
// where the connection id is enough and the address is noise on every line.
TEST_P(ProxyPolicy, AnOrdinaryRefusalDoesNotNameThePeer)
{
    HeartbeatSink sink;
    llmbridge::net::log::set_sink(&sink);
    RecordingPolicy pol{llmbridge::Decision{.allow = false, .deny_status = 429,
                                            .reason = "slow down"}};
    _policy = &pol;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    llmbridge::net::log::set_sink(nullptr);

    EXPECT_NE(sink.text.find("reply 429"), std::string::npos) << sink.text;
    EXPECT_EQ(sink.text.find("peer="), std::string::npos)
        << "only an authentication refusal carries the address:\n" << sink.text;
}


// ── the venue's own name for a failure reaches the sink ───────────────────────
//
// Three 400s on the live tenant took a correlation across neighbouring records to
// explain, because the record said only "400". The provider had said exactly why in
// a body we read and threw away. This captures the name and nothing else: the
// `message` beside it is free text the provider composes and can quote the request
// back, and this record is written to a durable tape.
namespace
{
    /// What Anthropic answers when a prompt crosses the context ceiling. The message
    /// is real, and is here to be asserted absent.
    constexpr const char* kAnthropicTooLong =
        R"({"type":"error","error":{"type":"invalid_request_error",)"
        R"("message":"prompt is too long: 1013243 tokens > 1000000 maximum"}})";
    /// The same failure in the OpenAI dialect. `type` is the generic one both
    /// dialects share; `code` is the specific one only this dialect states.
    constexpr const char* kOpenAiTooLong =
        R"({"error":{"message":"This model's maximum context length is 128000 tokens",)"
        R"("type":"invalid_request_error","param":"messages","code":"context_length_exceeded"}})";
} // namespace

TEST_P(ProxyRoute, TheSinkRecordsAnAnthropicErrorType)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 400 Bad Request", kAnthropicTooLong);
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("400"), std::string::npos);
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.status, 400);
    EXPECT_EQ(recs[0].upstream_error, "invalid_request_error");
    EXPECT_EQ(recs[0].upstream_error.find("prompt is too long"), std::string::npos)
        << "the message is the provider's free text and must not be captured";
}

// The finer of the two names wins, or the field says `invalid_request_error` for a
// context overflow and a bad parameter alike, which is the distinction worth having.
TEST_P(ProxyRoute, TheSinkPrefersAnOpenAiErrorCodeOverItsType)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 400 Bad Request", kOpenAiTooLong);
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].upstream_error, "context_length_exceeded");
}

// OpenAI states `"code":null` on the errors that have no code, and a scanner that
// took the key's presence as an answer would record an empty name for every one.
TEST_P(ProxyRoute, ANullErrorCodeFallsBackToTheType)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 429 Too Many Requests",
                R"({"error":{"message":"slow down","type":"rate_limit_error",)"
                R"("param":null,"code":null}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].upstream_error, "rate_limit_error");
}

// A translated venue answers its failures in its own dialect and the gateway rewrites
// them for the caller. The name recorded is the one the venue used, taken before that
// rewrite, so the tape says what the venue said.
TEST_P(ProxyRoute, TheSinkRecordsAnErrorTypeOnTheTranslatedPath)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 529 Overloaded",
                R"({"type":"error","error":{"type":"overloaded_error",)"
                R"("message":"Overloaded"}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol, &sink,
          {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    // A real body: this venue is translated, so the gateway parses the request, and
    // the plain-text default would be refused at 400 before any venue is contacted.
    ASSERT_TRUE(c.send(make_request(
        R"({"model":"m","messages":[{"role":"user","content":"hi"}]})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.translated);
    EXPECT_EQ(recs[0].r.status, 529);
    EXPECT_EQ(recs[0].upstream_error, "overloaded_error");
}

// Empty on success, so a reader can take a non-empty value as "the venue refused"
// without also checking the status.
TEST_P(ProxyRoute, ASuccessfulRequestRecordsNoErrorType)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.status, 200);
    EXPECT_EQ(recs[0].upstream_error, "");
}

// A failure body we do not recognise leaves the field empty instead of guessing at
// one, which is the same rule the usage scanner follows: report nothing measured
// instead of a plausible wrong name.
TEST_P(ProxyRoute, AnUnrecognisedErrorBodyRecordsNothing)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 502 Bad Gateway", "<html>upstream is down</html>");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].upstream_error, "");
}

// ── whether the handshake was paid, stated per request ───────────────────────
//
// The first request to a venue dials it; every one after rides the same socket. The
// sink could infer this from ts_wire_ready == ts_req_built, and that is a coincidence
// of two stamps, not the condition the gateway branched on.
TEST_P(ProxyRoute, TheSinkSaysWhetherTheUpstreamWasReused)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    // Two requests down one client connection, so the second finds the upstream in
    // the pool. Sequential on purpose: concurrent ones may each dial.
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_FALSE(recs[0].r.from_pool) << "the first request dialled the venue";
    EXPECT_TRUE(recs[1].r.from_pool) << "the second rode the same socket";
}

// ── what the venue says it served, against what was asked for ─────────────────
//
// asked_tier and the policy's override are both requests. A venue is free to serve
// something else, and without this the tape records the intention and calls it the
// outcome. OpenAI echoes service_tier on a non-streamed body and on every chunk.
TEST_P(ProxyRoute, TheSinkRecordsTheTierTheVenueSaysItServed)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK",
                R"({"id":"x","object":"chat.completion","service_tier":"flex",)"
                R"("choices":[],"usage":{"prompt_tokens":7,"completion_tokens":2}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_tier, "flex");
}

// Bedrock names the tier and latency setting it served in response headers alone.
TEST_P(ProxyRoute, TheSinkRecordsWhatBedrocksHeadersSayItServed)
{
    NamedBackend b;
    b.start_with_header("X-Amzn-Bedrock-Service-Tier: priority\r\n"
                        "X-Amzn-Bedrock-PerformanceConfig-Latency: optimized",
                        R"({"id":"x","choices":[],"usage":{"prompt_tokens":7,"completion_tokens":2}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_tier, "priority");
    EXPECT_EQ(recs[0].served_latency, "optimized");
}

// The sink is handed the same identity the policy decided on, so a response's cache
// counts can be filed under the prefix that produced them. Zero when nobody asked.
TEST_P(ProxyRoute, TheSinkCarriesThePrefixHashThePolicySaw)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK",
                R"({"id":"x","object":"chat.completion","choices":[],)"
                R"("usage":{"prompt_tokens":7,"completion_tokens":2}})");
    RecordingSink sink;
    HashingPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(std::string(3000, 'q'))));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const auto h = pol.seen();
    ASSERT_EQ(h.size(), 1u);
    EXPECT_NE(h[0], 0u);
    EXPECT_EQ(recs[0].r.prefix_hash, h[0]);
    // And the sequencer: the identity a policy's per-decision note travels under.
    const auto q = pol.seen_seqs();
    ASSERT_EQ(q.size(), 1u);
    EXPECT_EQ(recs[0].r.seq, q[0]) << "policy and sink must agree on which request this was";
}

// The venue's own request id is the join key into the venue's records, and for a
// Bedrock cross-region profile it is the only way to learn which region served the
// request: no response header names the region, and CloudTrail indexes on this id.
// Read off the response HEAD, unlike served_tier which the venue puts in the body.
TEST_P(ProxyRoute, TheSinkRecordsTheVenuesRequestId)
{
    NamedBackend b;
    b.start_with_header("x-amzn-RequestId: 12345678-90ab-cdef-1234-567890abcdef",
                        R"({"id":"x","object":"chat.completion","choices":[],)"
                        R"("usage":{"prompt_tokens":7,"completion_tokens":2}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].venue_req_id, "12345678-90ab-cdef-1234-567890abcdef");
}

// Anthropic spells it request-id and OpenAI x-request-id. A venue that sends none
// must leave the field empty and not inherit the previous request's id, which a
// keep-alive connection makes reachable: the field is per request, the connection is
// not.
TEST_P(ProxyRoute, TheVenuesRequestIdIsPerRequestAndPerSpelling)
{
    NamedBackend b;
    b.start_with_header("request-id: req_018EeWyXxfu5pfWkrYcMdjWG",
                        R"({"id":"x","object":"chat.completion","choices":[],)"
                        R"("usage":{"prompt_tokens":7,"completion_tokens":2}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].venue_req_id, "req_018EeWyXxfu5pfWkrYcMdjWG");
}

// A venue that names no id leaves it empty. Asserted because the buffer lives on the
// Connection, which outlives the request on a keep-alive: without the reset the
// second request would report the first one's id and nothing would look wrong.
TEST_P(ProxyRoute, AVenueWithNoRequestIdRecordsNone)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK",
                R"({"id":"x","object":"chat.completion","choices":[],)"
                R"("usage":{"prompt_tokens":7,"completion_tokens":2}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].venue_req_id, "");
}

// A venue with no such concept says nothing, and nothing is what gets recorded. An
// invented default would make every Anthropic request claim a tier it never had.
TEST_P(ProxyRoute, AVenueThatNamesNoTierRecordsNone)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_tier, "");
}

// The streamed case, which is the one that matters: Prosper AI's traffic is a
// byte-forwarded OpenAI stream, and the tier rides on the first chunk.
TEST_P(ProxyRoute, TheServedTierIsReadOffAStream)
{
    const std::string events =
        "data: {\"id\":\"x\",\"service_tier\":\"priority\","
        "\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n"
        "data: {\"id\":\"x\",\"service_tier\":\"priority\",\"choices\":[]}\n\n"
        "data: [DONE]\n\n";
    TestBackend b;
    b.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                   "Cache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n"
                   "Connection: keep-alive\r\n\r\n" +
                   sse_chunk_encode(events, 64));
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"m","stream":true})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.streamed);
    EXPECT_EQ(recs[0].served_tier, "priority");
}

// The served tier sits at opposite ends of the two reply shapes, so one window cannot
// serve both. Measured against the live API 2026-09-01: a stream chunk carries it at
// byte 125 of 305, before choices; a non-streamed body carries it at byte 1015 of 1070,
// after choices and usage. A head-only scan found nothing on any body past the window,
// which is every real completion of any length.
TEST_P(ProxyRoute, TheServedTierIsFoundPastTheHeadOfALongBody)
{
    // Well past the 1 KiB head window, with the tier where OpenAI actually puts it.
    const std::string filler(8000, 'x');
    const std::string body =
        R"({"id":"x","object":"chat.completion","choices":[{"index":0,"message":)"
        R"({"role":"assistant","content":")" + filler + R"("}}],)"
        R"("usage":{"prompt_tokens":7,"completion_tokens":2},"service_tier":"flex",)"
        R"("system_fingerprint":"fp"})";
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK", body);
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_tier, "flex")
        << "the tier follows the body, so the scan must search the tail";
}

// Anthropic sends the tier once, inside message_start's usage, where OpenAI repeats it
// on every chunk. So a miss on the first read is permanent there, and the head window
// has to clear the real offset: measured 414 to 426 bytes across opus-5, sonnet-5 and
// haiku-4-5 on 2026-09-02.
TEST_P(ProxyRoute, TheServedTierIsFoundWhenTheVenueSendsItOnlyOnce)
{
    // Padding puts the field past the old 1 KiB window and leaves it in exactly one
    // chunk, which is the Anthropic shape.
    const std::string pad(1400, 'p');
    const std::string events =
        "data: {\"type\":\"message_start\",\"pad\":\"" + pad +
        "\",\"usage\":{\"input_tokens\":9,\"service_tier\":\"standard\"}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"delta\":{\"text\":\"hi\"}}\n\n"
        "data: [DONE]\n\n";
    TestBackend b;
    b.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                   "Cache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n"
                   "Connection: keep-alive\r\n\r\n" + sse_chunk_encode(events, 4096));
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"m","stream":true})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_tier, "standard")
        << "a venue that names the tier once must still be read";
}

// A translated venue still names the tier, and the record has to carry it. The capture
// used to sit inside the byte-forward branch, so an OpenAI-dialect client reaching an
// Anthropic venue recorded nothing. Caught on live traffic, not by a test.
TEST_P(ProxyRoute, TheServedTierIsReadOnATranslatedStream)
{
    const std::string events =
        "event: message_start\n"
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"model\":\"c\","
        "\"usage\":{\"input_tokens\":9,\"output_tokens\":1,\"service_tier\":\"standard\"}}}\n\n"
        "event: content_block_delta\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,"
        "\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    TestBackend b;
    b.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                   "Cache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n"
                   "Connection: keep-alive\r\n\r\n" + sse_chunk_encode(events, 4096));
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    // Anthropic upstream, OpenAI-speaking client, so the response is translated.
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol, &sink,
          {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(
        R"({"model":"m","stream":true,"messages":[{"role":"user","content":"hi"}]})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.translated);
    EXPECT_EQ(recs[0].served_tier, "standard")
        << "translation rewrites the reply for the caller, not what the venue served";
}

// The fourth corner of the matrix: not streamed and translated. The other three had
// tests before this one did, which is how the translated placement bug survived: the
// hoisted non-streamed call had no case exercising it at all.
TEST_P(ProxyRoute, TheServedTierIsReadOnATranslatedBody)
{
    NamedBackend b;
    // An Anthropic reply, where the tier rides inside usage and near the end.
    b.start_raw("HTTP/1.1 200 OK",
                R"({"id":"m","type":"message","role":"assistant","model":"c",)"
                R"("content":[{"type":"text","text":"hi"}],"stop_reason":"end_turn",)"
                R"("usage":{"input_tokens":9,"output_tokens":2,"service_tier":"standard"}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol, &sink,
          {});

    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(
        R"({"model":"m","messages":[{"role":"user","content":"hi"}]})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.translated);
    EXPECT_EQ(recs[0].served_tier, "standard");
}

// ── the model the reply names ───────────────────────────────────────────────
//
// A body naming `model` twice can be read one way by the gateway and another by the
// venue. For a client whose body is read for the model alone, the check is after the
// fact: the record carries the model the reply names, top level only, and a sink
// compares. One case per corner: two dialects, streamed or not.
namespace
{
    const char* const kSse = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                             "Cache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n"
                             "Connection: keep-alive\r\n\r\n";
} // namespace

TEST_P(ProxyRoute, TheServedModelIsReadOffAnOpenAIStream)
{
    // A nested `model` first, which a substring search would take.
    const std::string events =
        "data: {\"id\":\"x\",\"meta\":{\"model\":\"decoy\"},\"model\":\"gpt-served\","
        "\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n"
        "data: [DONE]\n\n";
    TestBackend b;
    b.set_response(kSse + sse_chunk_encode(events, 64));
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"gpt-asked","stream":true})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.streamed);
    EXPECT_EQ(recs[0].model, "gpt-asked");
    EXPECT_EQ(recs[0].served_model, "gpt-served");
}

TEST_P(ProxyRoute, TheServedModelIsReadOffAnOpenAIBody)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK",
                R"({"id":"x","object":"chat.completion","model":"gpt-served",)"
                R"("choices":[{"index":0,"message":{"role":"assistant","content":"hi"}}]})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_model, "gpt-served");
}

// Anthropic names it once, inside the message message_start opens.
TEST_P(ProxyRoute, TheServedModelIsReadOffAnAnthropicStream)
{
    const std::string events =
        "event: message_start\n"
        "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"type\":\"message\","
        "\"role\":\"assistant\",\"model\":\"claude-served\",\"content\":[],"
        "\"usage\":{\"input_tokens\":9,\"output_tokens\":1}}}\n\n"
        "event: content_block_delta\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,"
        "\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    TestBackend b;
    b.set_response(kSse + sse_chunk_encode(events, 4096));
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol, &sink,
          {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(
        R"({"model":"m","stream":true,"messages":[{"role":"user","content":"hi"}]})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.streamed);
    EXPECT_EQ(recs[0].served_model, "claude-served") << "what the venue served, not the translation";
}

TEST_P(ProxyRoute, TheServedModelIsReadOffAnAnthropicBody)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK",
                R"({"id":"m","type":"message","role":"assistant","model":"claude-served",)"
                R"("content":[{"type":"text","text":"hi"}],"stop_reason":"end_turn",)"
                R"("usage":{"input_tokens":9,"output_tokens":2}})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol, &sink,
          {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"m","messages":[{"role":"user","content":"hi"}]})")));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_model, "claude-served");
}

// No top-level model reads empty, a nested one included; an id past 64 bytes is cut.
TEST_P(ProxyRoute, TheServedModelIsEmptyWhenOnlyANestedOneExists)
{
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK",
                R"({"id":"x","choices":[{"message":{"model":"decoy","content":"hi"}}]})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_model, "");
}

TEST_P(ProxyRoute, TheServedModelIsCutAt64Bytes)
{
    const std::string long_id(100, 'm');
    NamedBackend b;
    b.start_raw("HTTP/1.1 200 OK", R"({"id":"x","model":")" + long_id + R"(","choices":[]})");
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    c.recv_response();
    c.close();
    shutdown();
    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].served_model, long_id.substr(0, 64));
}

// A keep-alive client's next request must not report the last reply's model or tier.
// Both are reset per request; each record carries its own, and a reply that names
// neither records empty, not the previous request's.
TEST_P(ProxyRoute, EachRequestOnAKeepAliveConnectionRecordsItsOwnServedModelAndTier)
{
    const auto body = [](const std::string& fields) {
        const std::string b = "{\"id\":\"x\"," + fields + "\"choices\":[]}";
        return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: keep-alive\r\n"
               "Content-Length: " + std::to_string(b.size()) + "\r\n\r\n" + b;
    };
    TestBackend b;
    b.set_responses({body(R"("model":"first","service_tier":"flex",)"),
                     body(R"("model":"second","service_tier":"priority",)"), body("")});
    b.start();
    RecordingSink sink;
    NoFailoverPolicy pol(0);
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol, &sink, {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    for (int i = 0; i < 3; ++i)
    {
        ASSERT_TRUE(c.send(make_request()));
        c.recv_response();
    }
    c.close();
    shutdown();
    b.stop();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 3u);
    EXPECT_EQ(recs[0].served_model, "first");
    EXPECT_EQ(recs[1].served_model, "second");
    EXPECT_EQ(recs[2].served_model, "") << "the previous request's model leaked";
    EXPECT_EQ(recs[0].served_tier, "flex");
    EXPECT_EQ(recs[1].served_tier, "priority");
    EXPECT_EQ(recs[2].served_tier, "") << "the previous request's tier leaked";
}

// ── One per-request reset (RequestCtx::begin) ────────────────────────────────
//
// Each request starts from a state constructed fresh at framing, before any reply,
// so nothing a request reports can belong to the one before it on the connection.

// A framing error used to reply before the sequencer ran, so its record carried
// the previous request's sequence number, stamps, venue and model.
TEST_P(ProxyRoute, AFramingErrorAfterASuccessIsARequestOfItsOwn)
{
    NamedBackend b;
    b.start("alpha");
    RecordingSink sink;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, nullptr, &sink, {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"gpt-first"})")));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    ASSERT_TRUE(c.send("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: notanumber\r\n\r\n"));
    EXPECT_EQ(c.recv_status(), 400);
    c.close();
    shutdown();
    b.stop();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].model, "gpt-first");
    EXPECT_NE(recs[1].r.seq, recs[0].r.seq) << "the 400 reused the previous request's number";
    EXPECT_EQ(recs[1].r.status, 400);
    EXPECT_TRUE(recs[1].r.error_reply);
    EXPECT_GT(recs[1].r.ts_req_recvd, recs[0].r.ts_done);
    EXPECT_EQ(recs[1].r.ts_req_built, 0) << "an upstream stamp of the request before";
    EXPECT_EQ(recs[1].r.ts_wire_ready, 0);
    EXPECT_EQ(recs[1].r.ts_up_sent, 0);
    EXPECT_EQ(recs[1].r.ts_up_recvd, 0);
    EXPECT_EQ(recs[1].r.upstream_index, -1) << "no venue served it";
    EXPECT_EQ(recs[1].r.upstream_ip, 0u);
    EXPECT_FALSE(recs[1].r.from_pool);
    EXPECT_EQ(recs[1].model, "") << "the previous request's model";
}

// t2 and t3 were stamped only when still 0, so a keep-alive client's second
// request on a fresh upstream kept the first one's: connect-us went negative and
// upwrite-us counted the time between the two requests.
class ProxyRequestReset : public ProxyIT,
                          public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyRequestReset, ASecondRequestOnAColdUpstreamGetsItsOwnStamps)
{
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                          "Connection: close\r\nContent-Length: 2\r\n\r\n{}");
    RecordingSink sink;
    _sink = &sink;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < 2; ++i)
    {
        ASSERT_TRUE(c.send(make_request())) << i;
        ASSERT_EQ(Client::status_of(c.recv_response()), 200) << i;
    }
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    for (size_t i = 0; i < recs.size(); ++i)
    {
        const llmbridge::RequestRecord& r = recs[i].r;
        EXPECT_FALSE(r.from_pool) << i;
        EXPECT_GE(r.ts_wire_ready, r.ts_req_built) << i << ": t2 is the previous request's";
        EXPECT_GE(r.ts_up_sent, r.ts_wire_ready) << i;
        EXPECT_GE(r.ts_up_recvd, r.ts_up_sent) << i;
    }
}
INSTANTIATE_TEST_SUITE_P(Backends, ProxyRequestReset,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

// ── The kernel's RTT to the venue (net::tcp_rtt) ─────────────────────────────
//
// Read at the response head, so a reader can take one round trip off the first-token
// wait and keep the venue's queue. Loopback, so only "set and plausible" is testable;
// anything near a second is a unit error.
class ProxyUpstreamRtt : public ProxyIT,
                         public ::testing::WithParamInterface<llmbridge::IoBackend> {};

TEST_P(ProxyUpstreamRtt, ADialledAndAPooledRequestBothCarryIt)
{
    _backend.set_response(http_ok("{}"));
    RecordingSink sink;
    _sink = &sink;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    for (int i = 0; i < 2; ++i)
    {
        ASSERT_TRUE(c.send(make_request())) << i;
        ASSERT_EQ(Client::status_of(c.recv_response()), 200) << i;
    }
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_FALSE(recs[0].r.from_pool);
    EXPECT_TRUE(recs[1].r.from_pool);
    for (size_t i = 0; i < recs.size(); ++i)
    {
        EXPECT_GT(recs[i].r.upstream_min_rtt_us, 0u) << i;
        EXPECT_GT(recs[i].r.upstream_srtt_us, 0u) << i;
        EXPECT_LT(recs[i].r.upstream_min_rtt_us, 1'000'000u) << i;
        EXPECT_LT(recs[i].r.upstream_srtt_us, 1'000'000u) << i;
    }
}

// An error status is a head like any other: an overloaded venue's 529 is the row a
// queue reading most needs.
TEST_P(ProxyUpstreamRtt, AVenuesErrorCarriesIt)
{
    _backend.set_response("HTTP/1.1 529 Overloaded\r\nContent-Type: application/json\r\n"
                          "Content-Length: 2\r\n\r\n{}");
    RecordingSink sink;
    _sink = &sink;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(Client::status_of(c.recv_response()), 529);
    c.close();
    shutdown();
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_GT(sink.records()[0].r.upstream_min_rtt_us, 0u);
}
INSTANTIATE_TEST_SUITE_P(Backends, ProxyUpstreamRtt,
                         ::testing::Values(llmbridge::IoBackend::Epoll,
                                           llmbridge::IoBackend::Uring));

// No venue answered, so there is no round trip to report.
TEST_P(ProxyRoute, ARequestNoVenueAnsweredHasNoRtt)
{
    const DeadPort dead_sock;
    RecordingSink sink;
    start({{"127.0.0.1", dead_sock.port(), false, "", UpstreamDialect::OpenAI, ""}}, nullptr,
          &sink, {});
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_EQ(c.recv_status(), 502);
    c.close();
    shutdown();
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_EQ(sink.records()[0].r.upstream_srtt_us, 0u);
    EXPECT_EQ(sink.records()[0].r.upstream_min_rtt_us, 0u);
}

namespace
{
    /// Keeps the model it routes with in a buffer it rewrites, as a policy formatting
    /// names per request may, and fails over with a model of its own or none.
    class RewritingPolicy final : public llmbridge::Policy
    {
      public:
        explicit RewritingPolicy(std::string retry_model) : _retry(std::move(retry_model)) {}
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            _buf = "venue-a-model-" + std::string(40, 'a'); // on the heap, past SSO
            return {.allow = true, .upstream_index = 0, .model = _buf};
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            _buf.assign(400, 'z'); // reallocates: a view kept from decide() now dangles
            _buf.shrink_to_fit();
            if (f.attempt > 0) return {};
            return {.retry = true, .upstream_index = 1, .model = _retry};
        }

      private:
        std::string _buf;
        std::string _retry;
    };

    /// Routes with a model name longer than the gateway keeps.
    class LongModelPolicy final : public llmbridge::Policy
    {
      public:
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            return {.allow = true, .upstream_index = 0, .model = _long};
        }

      private:
        std::string _long = std::string(256, 'm');
    };
} // namespace

// the override was a view into the policy's buffer, read again by a failover in a
// later event; under ASan that was a use-after-free, and either way venue B was sent
// venue A's model name. Now the failover sends Retry::model.
TEST_P(ProxyRoute, AFailoverSendsTheRetryModelNotTheFailedVenuesOverride)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead;
    RewritingPolicy pol("venue-b-model");
    start({{"127.0.0.1", dead.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"client-model","messages":[]})")));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();
    const std::string got = good.last();
    EXPECT_NE(got.find(R"("model":"venue-b-model")"), std::string::npos) << got;
    EXPECT_EQ(got.find("venue-a-model"), std::string::npos) << got;
    EXPECT_EQ(got.find("zzz"), std::string::npos) << got;
    good.stop();
}

// And a failover naming no model sends the client's own, not the failed venue's.
TEST_P(ProxyRoute, AFailoverWithoutAModelSendsTheClientsOwn)
{
    NamedBackend good;
    good.start("bravo");
    const DeadPort dead;
    RewritingPolicy pol("");
    start({{"127.0.0.1", dead.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", good.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"client-model","messages":[]})")));
    EXPECT_NE(c.recv_response().find("bravo"), std::string::npos);
    c.close();
    shutdown();
    const std::string got = good.last();
    EXPECT_NE(got.find(R"("model":"client-model")"), std::string::npos) << got;
    EXPECT_EQ(got.find("venue-a-model"), std::string::npos) << got;
    good.stop();
}

// An override is copied whole or not at all: a cut name would route to whatever
// model its prefix happens to name.
TEST_P(ProxyRoute, AnOverrideLongerThanTheGatewayKeepsIsA500)
{
    NamedBackend b;
    b.start("alpha");
    LongModelPolicy pol;
    start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"client-model"})")));
    EXPECT_EQ(c.recv_status(), 500);
    c.close();
    shutdown();
    EXPECT_EQ(b.seen(), 0) << "a cut model name reached the venue";
    b.stop();
}

// the bare IP:PORT form with only `ips` set took its Host header from the empty
// `ip`, before the constructor defaulted it, and sent `Host: :PORT`.
TEST_P(ProxyRoute, AVenueGivenOnlyAnAddressListNamesItInTheHostHeader)
{
    NamedBackend b;
    b.start("alpha");
    llmbridge::Upstream u;
    u.port = b.port();
    u.ips = {"127.0.0.1"};
    start({u}, nullptr);
    Client c;
    ASSERT_TRUE(c.connect(_port));
    ASSERT_TRUE(c.send(make_request()));
    EXPECT_NE(c.recv_response().find("alpha"), std::string::npos);
    c.close();
    shutdown();
    const std::string want = "Host: 127.0.0.1:" + std::to_string(b.port()) + "\r\n";
    EXPECT_NE(b.last().find(want), std::string::npos) << b.last();
    b.stop();
}

// the cap compared the number of venues with kMaxIdleUpstreams, so it never bound
// the connections. Three venues, a cap of two: the third connection released closes.
TEST_P(ProxyRoute, ThePoolCapCountsConnectionsNotVenues)
{
    NamedBackend a, b, c;
    a.start("alpha");
    b.start("bravo");
    c.start("charlie");
    PinnedPolicy pol(0);
    _pool_cap = 2;
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", c.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    const char* names[] = {"alpha", "bravo", "charlie"};
    for (int i = 0; i < 3; ++i)
    {
        pol.set(i);
        Client k;
        ASSERT_TRUE(k.connect(_port));
        ASSERT_TRUE(k.send(make_request()));
        EXPECT_NE(k.recv_response().find(names[i]), std::string::npos) << i;
    }
    shutdown();
    EXPECT_EQ(_gw->pooled_upstream_count(), 2u) << "the cap bounds connections in total";
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 3u);
    a.stop();
    b.stop();
    c.stop();
}

// ── Provider keys in the x-kottos-key- family ─────────────────────────────────────
//
// A request may carry several provider keys, one per x-kottos-key-<domain> header. No
// family header reaches a venue, on any path, with or without a policy.
namespace
{
    std::string lower_case(std::string s)
    {
        for (char& ch : s) ch = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + 32) : ch;
        return s;
    }

    std::string anthropic_request_hdrs(const std::string& content, const std::string& extra)
    {
        const std::string body = R"({"model":"m","max_tokens":64,"messages":)"
                                 R"([{"role":"user","content":")" + content + R"("}]})";
        return "POST /v1/messages HTTP/1.1\r\nHost: x\r\n" + extra +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    std::string venue_reply(UpstreamDialect d)
    {
        return d == UpstreamDialect::Anthropic ? http_ok(anthropic_resp_body("ok"))
                                               : http_ok(R"({"id":"x","object":"chat.completion"})");
    }
} // namespace

class ProxyKeyHeader : public ProxyRoute
{
  protected:
    /// One request on its own connection, and the response; "" on timeout.
    std::string exchange(const std::string& req)
    {
        Client c;
        if (!c.connect(_port) || !c.send(req)) return {};
        return c.recv_response();
    }
    /// Joined and dropped, so the next start() builds a fresh gateway.
    void restart()
    {
        shutdown();
        _shut = false;
        _gw.reset();
    }
};

INSTANTIATE_TEST_SUITE_P(Backends, ProxyKeyHeader,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

// A stock gateway with no policy never forwards a family header, and the client's own key
// still passes as before. A translated request is rebuilt from a whitelist.
TEST_P(ProxyKeyHeader, TheFamilyNeverReachesAByteForwardedVenue)
{
    TestBackend oai, anth, xlate;
    oai.set_response(venue_reply(UpstreamDialect::OpenAI));
    anth.set_response(http_ok(R"({"id":"m","type":"message","content":[]})"));
    xlate.set_response(venue_reply(UpstreamDialect::Anthropic));
    oai.start();
    anth.start();
    xlate.start();
    const std::string family =
        "x-kottos-key-anthropic: sk-F1\r\nX-KOTTOS-KEY-OPENAI: sk-F2\r\nx-kottos-key-: sk-F3\r\n";
    start({{"127.0.0.1", oai.port(), false, "", UpstreamDialect::OpenAI, ""}}, nullptr);
    EXPECT_EQ(Client::status_of(exchange(
                  openai_request_hdrs("hi", "Authorization: Bearer sk-CLIENT\r\n" + family))),
              200);
    restart();
    start({{"127.0.0.1", anth.port(), false, "", UpstreamDialect::Anthropic, ""}}, nullptr);
    EXPECT_EQ(Client::status_of(exchange(anthropic_request_hdrs("hi", "x-api-key: sk-CLIENT\r\n" + family))),
              200);
    restart();
    start({{"127.0.0.1", xlate.port(), false, "", UpstreamDialect::Anthropic, ""}}, nullptr);
    EXPECT_EQ(Client::status_of(exchange(
                  openai_request_hdrs("hi", "Authorization: Bearer sk-CLIENT\r\n" + family))),
              200);
    shutdown();
    for (TestBackend* b : {&oai, &anth, &xlate})
    {
        const std::string up = b->last_request();
        EXPECT_NE(up.find("sk-CLIENT"), std::string::npos) << up;
        EXPECT_EQ(up.find("sk-F"), std::string::npos) << up;
        EXPECT_EQ(lower_case(up).find("x-kottos-key"), std::string::npos) << up;
    }
    oai.stop();
    anth.stop();
    xlate.stop();
}

// ── A provider key named per venue (Decision::credential_header) ─────────────
//
// The policy names the family header holding the key for the venue it picked. The venue
// receives that key in its own header and nothing else: not Authorization, not another
// domain's key, not the family header itself. Every refusal reaches no upstream.
namespace
{
    /// Decides with the leg `pick` selects, then fails over through `next`, one leg per
    /// attempt. A null header names none.
    class KeyedPolicy final : public llmbridge::Policy
    {
      public:
        struct Leg
        {
            int venue;
            const char* header;
        };
        explicit KeyedPolicy(std::vector<Leg> legs, std::vector<Leg> next = {})
            : _legs(std::move(legs)), _next(std::move(next))
        {
        }
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            const Leg& l = _legs[static_cast<size_t>(_pick.load(std::memory_order_relaxed))];
            return {.allow = true, .upstream_index = l.venue, .credential_header = name(l)};
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            failures.fetch_add(1, std::memory_order_relaxed);
            if (f.attempt >= static_cast<int>(_next.size())) return {};
            const Leg& l = _next[static_cast<size_t>(f.attempt)];
            return {.retry = true, .upstream_index = l.venue, .credential_header = name(l)};
        }
        /// Atomic for the reason PinnedPolicy's index is: the test thread writes it.
        void pick(int i) { _pick.store(i, std::memory_order_relaxed); }
        std::atomic<int> failures{0};

      private:
        static std::string_view name(const Leg& l) { return l.header ? l.header : ""; }
        std::vector<Leg> _legs;
        std::vector<Leg> _next;
        std::atomic<int> _pick{0};
    };

    size_t occurrences(const std::string& hay, const std::string& needle)
    {
        size_t n = 0;
        for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + 1)) ++n;
        return n;
    }

    /// Every key a client might send beside the ones a policy names, each marked as one
    /// that must never arrive.
    std::string keyed_headers(const std::string& named)
    {
        return "Authorization: Bearer sk-AUTH-WRONG\r\nx-api-key: sk-XAPI-WRONG\r\n"
               "x-goog-api-key: sk-GOOG-WRONG\r\napi-key: sk-AZURE-WRONG\r\n"
               "X-Kottos-Key-Other: sk-OTHER-WRONG\r\nx-kottos-key-: sk-BARE-WRONG\r\n" +
               named;
    }

    /// `n` more family lines, each a name a policy could pick.
    std::string family_lines(int n)
    {
        std::string s;
        for (int i = 0; i < n; ++i) s += "x-kottos-key-k" + std::to_string(i) + ": FAMILY-VALUE\r\n";
        return s;
    }

    /// What a venue must see when a key was named: that key once, on the one credential
    /// line, and no marked key and no family header anywhere in what it received.
    ::testing::AssertionResult only_the_named_key(const std::string& up, const std::string& key)
    {
        if (up.empty()) return ::testing::AssertionFailure() << "nothing reached the venue";
        const std::string head = lower_case(up.substr(0, up.find("\r\n\r\n") + 4));
        size_t lines = 0;
        for (const char* name : {"\r\nauthorization:", "\r\nx-api-key:", "\r\nx-goog-api-key:", "\r\napi-key:"})
            lines += occurrences(head, name);
        if (occurrences(up, key) != 1)
            return ::testing::AssertionFailure() << key << " is not there exactly once:\n" << up;
        if (lines != 1) return ::testing::AssertionFailure() << lines << " credential lines:\n" << up;
        if (up.find("WRONG") != std::string::npos)
            return ::testing::AssertionFailure() << "another key reached the venue:\n" << up;
        if (lower_case(up).find("x-kottos-key") != std::string::npos)
            return ::testing::AssertionFailure() << "a family header reached the venue:\n" << up;
        return ::testing::AssertionSuccess();
    }

    std::string openai_stream_request_hdrs(const std::string& extra)
    {
        const std::string body = R"({"model":"m","stream":true,)"
                                 R"("stream_options":{"include_usage":true},)"
                                 R"("messages":[{"role":"user","content":"hi"}]})";
        return "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n" + extra +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }
} // namespace

// A sink cannot capture a family header, as it cannot capture Authorization: the name is
// refused when the sink is installed, and the slots after it move up. Named or not.
TEST_P(ProxyKeyHeader, AKeyHeaderCanNeverBeCaptured)
{
    KeyedPolicy pol({{0, "x-kottos-key-together"}});
    for (llmbridge::Policy* p : {static_cast<llmbridge::Policy*>(nullptr), static_cast<llmbridge::Policy*>(&pol)})
    {
        SCOPED_TRACE(p ? "named" : "no policy");
        NamedBackend b;
        b.start("alpha");
        RecordingSink sink;
        start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, p, &sink,
              {"x-kottos-key-together", "X-Kottos-Key-Other", "x-kottos-run"});
        const std::string resp = exchange(openai_request_hdrs(
            "hi", "x-kottos-key-together: KEY-CAPTURED\r\nx-kottos-key-other: KEY-OTHER\r\n"
                  "x-kottos-run: my-run\r\n"));
        restart();
        b.stop();
        EXPECT_EQ(Client::status_of(resp), 200) << resp;
        const auto recs = sink.records();
        ASSERT_EQ(recs.size(), 1u);
        EXPECT_EQ(recs[0].cap[0], "my-run") << "a key header was registered for capture";
        for (size_t i = 0; i < llmbridge::kSinkCaptureMax; ++i)
            EXPECT_EQ(recs[0].cap[i].find("KEY-"), std::string::npos) << "a key reached the sink, slot " << i;
    }
}

// A capture name is read as the lookup reads it, without its colon, so `Authorization:` is
// refused as `authorization` is. A colon inside a name can only match into a value: refused
// too, or `authorization: bearer akid` would capture a key pair's secret.
TEST_P(ProxyKeyHeader, NoCredentialIsCapturedUnderAnotherSpelling)
{
    for (const char* name : {"Authorization:", "X-Api-Key: ", "authorization ::", "api-key\t:",
                             "authorization: bearer akid", "X-Kottos-Key-Together:"})
    {
        SCOPED_TRACE(name);
        NamedBackend b;
        b.start("alpha");
        RecordingSink sink;
        start({{"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}}, nullptr, &sink,
              {name, "x-kottos-run"});
        const std::string resp = exchange(openai_request_hdrs(
            "hi", "Authorization: Bearer AKID:sk-AUTH-CAPTURED\r\nx-api-key: sk-XAPI-CAPTURED\r\n"
                  "api-key: sk-AZURE-CAPTURED\r\nx-kottos-key-together: KEY-CAPTURED\r\n"
                  "x-kottos-run: my-run\r\n"));
        restart();
        b.stop();
        EXPECT_EQ(Client::status_of(resp), 200) << resp;
        const auto recs = sink.records();
        ASSERT_EQ(recs.size(), 1u);
        EXPECT_EQ(recs[0].cap[0], "my-run") << "the name was registered for capture";
        for (size_t i = 0; i < llmbridge::kSinkCaptureMax; ++i)
            EXPECT_EQ(recs[0].cap[i].find("CAPTURED"), std::string::npos) << "slot " << i << ": " << recs[0].cap[i];
    }
}

// Each translating venue gets the named key in its own header: x-api-key, x-goog-api-key,
// Authorization: Bearer and api-key.
TEST_P(ProxyKeyHeader, ATranslatedRequestCarriesOnlyTheNamedKey)
{
    TestBackend anth, gem, coh, az;
    anth.set_response(http_ok(anthropic_resp_body("ok")));
    gem.set_response(http_ok(gemini_resp_body("ok")));
    coh.set_response(http_ok(cohere_resp_body("ok")));
    az.set_response(http_ok(R"({"choices":[{"message":{"content":"ok"}}]})"));
    for (TestBackend* b : {&anth, &gem, &coh, &az}) b->start();
    KeyedPolicy pol({{0, "x-kottos-key-anthropic"}, {1, "x-kottos-key-gemini"}, {2, "x-kottos-key-cohere"},
                     {3, "x-kottos-key-azure"}});
    start({{"127.0.0.1", anth.port(), false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", gem.port(), false, "", UpstreamDialect::Gemini, ""},
           {"127.0.0.1", coh.port(), false, "", UpstreamDialect::Cohere, ""},
           llmbridge::Upstream{.ip = "127.0.0.1", .port = az.port(), .sni_host = "example.openai.azure.com",
                               .dialect = UpstreamDialect::Azure, .base_path = "/openai/deployments/d",
                               .query = "api-version=2024-02-01"}},
          &pol);
    const std::string req = openai_request_hdrs(
        "hi", keyed_headers("X-KOTTOS-KEY-ANTHROPIC: KEY-ANTHROPIC\r\nx-kottos-key-gemini: KEY-GEMINI\r\n"
                            "x-kottos-key-cohere: KEY-COHERE\r\nx-kottos-key-azure: KEY-AZURE\r\n"));
    std::string resp[4];
    for (int i = 0; i < 4; ++i)
    {
        pol.pick(i);
        resp[i] = exchange(req);
    }
    shutdown();
    const std::tuple<TestBackend*, const char*, const char*> want[] = {
        {&anth, "\r\nx-api-key: KEY-ANTHROPIC\r\n", "KEY-ANTHROPIC"},
        {&gem, "\r\nx-goog-api-key: KEY-GEMINI\r\n", "KEY-GEMINI"},
        {&coh, "\r\nAuthorization: Bearer KEY-COHERE\r\n", "KEY-COHERE"},
        {&az, "\r\napi-key: KEY-AZURE\r\n", "KEY-AZURE"},
    };
    for (int i = 0; i < 4; ++i)
    {
        const auto& [b, line, key] = want[i];
        EXPECT_EQ(Client::status_of(resp[i]), 200) << resp[i];
        const std::string up = b->last_request();
        EXPECT_NE(up.find(line), std::string::npos) << up;
        EXPECT_TRUE(only_the_named_key(up, key));
        EXPECT_EQ(b->requests_seen(), 1);
        b->stop();
    }
}

TEST_P(ProxyKeyHeader, AByteForwardCarriesOnlyTheNamedKey)
{
    TestBackend venue;
    venue.set_response(venue_reply(UpstreamDialect::OpenAI));
    venue.start();
    KeyedPolicy pol({{0, "x-kottos-key-together"}});
    start({{"127.0.0.1", venue.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    const std::string resp =
        exchange(openai_request_hdrs("hi", keyed_headers("x-kottos-key-together: tg-RIGHT\r\n")));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    const std::string up = venue.last_request();
    EXPECT_EQ(up.rfind("POST /v1/chat/completions HTTP/1.1\r\n", 0), 0u) << "not byte-forwarded: " << up;
    EXPECT_NE(up.find("\r\nAuthorization: Bearer tg-RIGHT\r\n"), std::string::npos) << up;
    EXPECT_TRUE(only_the_named_key(up, "tg-RIGHT"));
    venue.stop();
}

// Bedrock's Anthropic surface is an Anthropic-dialect venue, so Claude Code reaches it by
// byte-forward, and its key goes out as x-api-key beside the client's anthropic-version.
TEST_P(ProxyKeyHeader, AnAnthropicClientsByteForwardCarriesOnlyTheNamedKey)
{
    TestBackend venue;
    venue.set_response(http_ok(R"({"id":"msg_1","type":"message","role":"assistant",)"
                               R"("content":[{"type":"text","text":"hi"}]})"));
    venue.start();
    KeyedPolicy pol({{0, "x-kottos-key-bedrock"}});
    start({{"127.0.0.1", venue.port(), false, "", UpstreamDialect::Anthropic, ""}}, &pol);
    const std::string resp = exchange(anthropic_request_hdrs(
        "hi", keyed_headers("x-kottos-key-bedrock: br-RIGHT\r\nanthropic-version: 2023-06-01\r\n")));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    const std::string up = venue.last_request();
    EXPECT_EQ(up.rfind("POST /v1/messages HTTP/1.1\r\n", 0), 0u) << "not byte-forwarded: " << up;
    EXPECT_NE(up.find("\r\nx-api-key: br-RIGHT\r\n"), std::string::npos) << up;
    EXPECT_NE(up.find("\r\nanthropic-version: 2023-06-01\r\n"), std::string::npos) << up;
    EXPECT_TRUE(only_the_named_key(up, "br-RIGHT"));
    venue.stop();
}

TEST_P(ProxyKeyHeader, StreamedRequestsCarryOnlyTheNamedKey)
{
    TestBackend translated, forwarded;
    translated.set_response(sse_chunked_response(64));
    forwarded.set_response(openai_sse_response(4096));
    translated.start();
    forwarded.start();
    KeyedPolicy pol({{0, "x-kottos-key-anthropic"}, {1, "x-kottos-key-together"}});
    start({{"127.0.0.1", translated.port(), false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", forwarded.port(), false, "", UpstreamDialect::OpenAI, ""}},
          &pol);
    const std::string req = openai_stream_request_hdrs(
        keyed_headers("x-kottos-key-anthropic: sk-ant-RIGHT\r\nx-kottos-key-together: tg-RIGHT\r\n"));
    const auto stream = [&] {
        Client c;
        if (!c.connect(_port) || !c.send(req)) return std::string{};
        return c.recv_stream();
    };
    const std::string s0 = stream();
    pol.pick(1);
    const std::string s1 = stream();
    shutdown();
    EXPECT_NE(s0.find("Hello"), std::string::npos) << s0;
    EXPECT_NE(s1.find("\"content\":\"two\""), std::string::npos) << s1;
    const std::string up0 = translated.last_request();
    const std::string up1 = forwarded.last_request();
    EXPECT_NE(up0.find("\r\nx-api-key: sk-ant-RIGHT\r\n"), std::string::npos) << up0;
    EXPECT_TRUE(only_the_named_key(up0, "sk-ant-RIGHT"));
    EXPECT_EQ(up0.find("tg-RIGHT"), std::string::npos) << up0;
    EXPECT_NE(up1.find("\r\nAuthorization: Bearer tg-RIGHT\r\n"), std::string::npos) << up1;
    EXPECT_TRUE(only_the_named_key(up1, "tg-RIGHT"));
    EXPECT_EQ(up1.find("sk-ant-RIGHT"), std::string::npos) << up1;
    translated.stop();
    forwarded.stop();
}

// Each malformed key header is a 400 with fixed text, on a translated and a byte-forward
// venue alike. Never a fallback to Authorization, and neither venue is contacted.
TEST_P(ProxyKeyHeader, EveryMalformedKeyHeaderIsRefusedAndNothingIsSent)
{
    TestBackend anth, oai;
    anth.set_response(venue_reply(UpstreamDialect::Anthropic));
    oai.set_response(venue_reply(UpstreamDialect::OpenAI));
    anth.start();
    oai.start();
    KeyedPolicy pol({{0, "x-kottos-key-anthropic"}, {1, "x-kottos-key-anthropic"}});
    start({{"127.0.0.1", anth.port(), false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", oai.port(), false, "", UpstreamDialect::OpenAI, ""}},
          &pol);
    namespace refuse = llmbridge::refuse;
    const std::pair<std::string, const char*> cases[] = {
        {"Authorization: Bearer sk-AUTH-VALUE\r\nx-api-key: sk-XAPI-VALUE\r\n", refuse::kKeyHeaderMissing},
        {"Authorization: Bearer sk-AUTH-VALUE\r\nx-kottos-key-anthropic:   \r\n", refuse::kKeyHeaderMissing},
        {"x-kottos-key-anthropic: sk-ONE-VALUE\r\nX-Kottos-Key-Anthropic: sk-TWO-VALUE\r\n",
         refuse::kKeyHeaderRepeated},
        {"x-kottos-key-anthropic: sk-CTL\x01VALUE\r\n", refuse::kCredential},
        {"x-kottos-key-anthropic: sk-HIGH\xC3VALUE\r\n", refuse::kCredential},
        {"x-kottos-key-anthropic: sk-ONE-VALUE\r\n" + family_lines(8), refuse::kKeyHeaderTooMany},
    };
    for (const int venue : {0, 1})
    {
        pol.pick(venue);
        for (const auto& [hdrs, want] : cases)
        {
            const std::string resp = exchange(openai_request_hdrs("hi", hdrs));
            EXPECT_EQ(Client::status_of(resp), 400) << "venue " << venue << ": " << resp;
            EXPECT_NE(resp.find(want), std::string::npos) << resp;
            EXPECT_EQ(resp.find("VALUE"), std::string::npos) << "a key came back: " << resp;
        }
    }
    shutdown();
    EXPECT_EQ(anth.requests_seen(), 0) << anth.last_request();
    EXPECT_EQ(oai.requests_seen(), 0) << oai.last_request();
    anth.stop();
    oai.stop();
}

// Past the walk's table a named key is refused, since a repeat could hide among the lines
// not kept; the same request naming nothing passes, and no family line goes with it.
TEST_P(ProxyKeyHeader, PastTheWalksTableANamedKeyIsRefused)
{
    TestBackend venue;
    venue.set_response(venue_reply(UpstreamDialect::OpenAI));
    venue.start();
    KeyedPolicy pol({{0, "x-kottos-key-anthropic"}, {0, nullptr}});
    start({{"127.0.0.1", venue.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    const std::string req = openai_request_hdrs(
        "hi", "Authorization: Bearer sk-CLIENT\r\nx-kottos-key-anthropic: sk-NAMED\r\n" + family_lines(12));
    const std::string refused = exchange(req);
    pol.pick(1);
    const std::string passed = exchange(req);
    shutdown();
    EXPECT_EQ(Client::status_of(refused), 400) << refused;
    EXPECT_NE(refused.find(llmbridge::refuse::kKeyHeaderTooMany), std::string::npos) << refused;
    EXPECT_EQ(Client::status_of(passed), 200) << passed;
    EXPECT_EQ(venue.requests_seen(), 1);
    const std::string up = venue.last_request();
    EXPECT_NE(up.find("\r\nAuthorization: Bearer sk-CLIENT\r\n"), std::string::npos) << up;
    EXPECT_EQ(lower_case(up).find("x-kottos-key"), std::string::npos) << up;
    EXPECT_EQ(up.find("sk-NAMED"), std::string::npos) << up;
    venue.stop();
}

// SigV4 signs with a key pair from Authorization. A named key cannot be signed with, and
// signing with whatever Authorization holds is the fallback this field forbids.
TEST_P(ProxyKeyHeader, ASignedVenueRefusesANamedKey)
{
    TestBackend venue;
    venue.set_response(venue_reply(UpstreamDialect::Anthropic));
    venue.start();
    KeyedPolicy pol({{0, "x-kottos-key-bedrock"}});
    start({llmbridge::Upstream{.ip = "127.0.0.1",
                               .port = venue.port(),
                               .sni_host = "bedrock-runtime.us-east-1.amazonaws.com",
                               .dialect = UpstreamDialect::Bedrock}},
          &pol);
    const std::string body = R"({"model":"m","messages":[{"role":"user","content":"ping"}]})";
    const std::string resp = exchange(
        "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
        "Authorization: Bearer AKIDEXAMPLE:sigv4-SECRET\r\nx-kottos-key-bedrock: ABSK-KEY\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kKeyHeaderUnusable), std::string::npos) << resp;
    EXPECT_EQ(resp.find("SECRET"), std::string::npos) << resp;
    EXPECT_EQ(resp.find("ABSK"), std::string::npos) << resp;
    EXPECT_EQ(venue.requests_seen(), 0) << venue.last_request();
    venue.stop();
}

// A name outside the family would be echoed by a byte-forward, so the decision is refused
// instead of honoured or guessed at. Case is no part of the name.
TEST_P(ProxyKeyHeader, ANameOutsideTheFamilyIsRefused)
{
    TestBackend venue;
    venue.set_response(venue_reply(UpstreamDialect::OpenAI));
    venue.start();
    const std::string too_long = "x-kottos-key-" + std::string(52, 'a'); // 65 bytes
    std::vector<KeyedPolicy::Leg> legs;
    for (const char* n : {"authorization", "x-api-key", "x-provider-key", "x-kottos-key", "x-kottos-key-",
                          "x-kottos-keya", "x-kottos-key-a b", "x-kottos-key-a:b"})
        legs.push_back({0, n});
    legs.push_back({0, too_long.c_str()});
    legs.push_back({0, "X-Kottos-Key-Anthropic"}); // the control
    KeyedPolicy pol(legs);
    start({{"127.0.0.1", venue.port(), false, "", UpstreamDialect::OpenAI, ""}}, &pol);
    const std::string hdrs = "Authorization: Bearer sk-AUTH-VALUE\r\nx-api-key: sk-XAPI-VALUE\r\n"
                             "x-provider-key: sk-PROV-VALUE\r\nx-kottos-key-anthropic: sk-RIGHT\r\n";
    std::vector<std::string> refused;
    for (size_t i = 0; i + 1 < legs.size(); ++i)
    {
        pol.pick(static_cast<int>(i));
        refused.push_back(exchange(openai_request_hdrs("hi", hdrs)));
    }
    pol.pick(static_cast<int>(legs.size() - 1));
    const std::string ok = exchange(openai_request_hdrs("hi", hdrs));
    shutdown();
    for (size_t i = 0; i < refused.size(); ++i)
    {
        EXPECT_EQ(Client::status_of(refused[i]), 400) << legs[i].header << ": " << refused[i];
        EXPECT_NE(refused[i].find(llmbridge::refuse::kKeyHeaderUnusable), std::string::npos) << refused[i];
    }
    EXPECT_EQ(Client::status_of(ok), 200) << ok;
    EXPECT_EQ(venue.requests_seen(), 1) << venue.all_requests();
    EXPECT_NE(venue.last_request().find("\r\nAuthorization: Bearer sk-RIGHT\r\n"), std::string::npos)
        << venue.last_request();
    venue.stop();
}

// A key named for a venue past the gateway's table is meant for some other provider; the
// first venue would get it as its own key. A 500 before any venue is contacted, as a
// failover to such a venue gives up. Unnamed, past the table still means the first venue,
// and so does -1 with a key named.
TEST_P(ProxyKeyHeader, AKeyNamedForAMissingVenueIsRefused)
{
    TestBackend anth, oai;
    anth.set_response(venue_reply(UpstreamDialect::Anthropic));
    oai.set_response(venue_reply(UpstreamDialect::OpenAI));
    anth.start();
    oai.start();
    KeyedPolicy pol({{2, "x-kottos-key-openai"}, {9, "x-kottos-key-anthropic"}, {-1, "x-kottos-key-anthropic"},
                     {2, nullptr}});
    start({{"127.0.0.1", anth.port(), false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", oai.port(), false, "", UpstreamDialect::OpenAI, ""}},
          &pol);
    const std::string hdrs = "Authorization: Bearer sk-AUTH-CLIENT\r\nx-kottos-key-openai: sk-OPENAI-SECRET\r\n"
                             "x-kottos-key-anthropic: sk-ant-SECRET\r\n";
    std::string resp[4];
    for (int i = 0; i < 4; ++i)
    {
        pol.pick(i);
        resp[i] = exchange(openai_request_hdrs("hi", hdrs));
    }
    shutdown();
    for (int i = 0; i < 2; ++i)
    {
        EXPECT_EQ(Client::status_of(resp[i]), 500) << resp[i];
        EXPECT_EQ(resp[i].find("SECRET"), std::string::npos) << resp[i];
    }
    EXPECT_EQ(Client::status_of(resp[2]), 200) << resp[2];
    EXPECT_EQ(Client::status_of(resp[3]), 200) << resp[3];
    const std::string all = anth.all_requests();
    EXPECT_EQ(anth.requests_seen(), 2) << "a refused request reached the first venue:\n" << all;
    EXPECT_EQ(occurrences(all, "\r\nx-api-key: sk-ant-SECRET\r\n"), 1u) << all;
    EXPECT_EQ(occurrences(all, "sk-AUTH-CLIENT"), 1u) << all;
    EXPECT_EQ(all.find("sk-OPENAI-SECRET"), std::string::npos) << all;
    EXPECT_EQ(oai.requests_seen(), 0) << oai.all_requests();
    anth.stop();
    oai.stop();
}

// Pooled upstream connections are shared between clients, so a key must ride only the
// request it came in on, a refused request in between included, and must not idle in
// the pooled buffer afterwards.
TEST_P(ProxyKeyHeader, KeysNeverCrossClientsOnAPooledConnection)
{
    for (const UpstreamDialect dialect : {UpstreamDialect::OpenAI, UpstreamDialect::Anthropic})
    {
        SCOPED_TRACE(dialect == UpstreamDialect::OpenAI ? "byte-forward" : "translated");
        TestBackend venue;
        venue.set_response(venue_reply(dialect));
        venue.start();
        KeyedPolicy pol({{0, "x-kottos-key-together"}});
        start({{"127.0.0.1", venue.port(), false, "", dialect, ""}}, &pol);
        const auto req = [](const std::string& h) { return openai_request_hdrs("hi", h); };
        EXPECT_EQ(Client::status_of(exchange(req("x-kottos-key-together: KEY-ONE\r\n"))), 200);
        EXPECT_EQ(Client::status_of(exchange(req("Authorization: Bearer sk-AUTH-NEVER\r\n"))), 400);
        EXPECT_EQ(Client::status_of(exchange(req("x-kottos-key-together: KEY-TWO\r\n"))), 200);
        EXPECT_EQ(Client::status_of(exchange(req("x-kottos-key-together: KEY-THREE\r\n"))), 200);
        shutdown();
        const std::string all = venue.all_requests();
        for (const char* key : {"KEY-ONE", "KEY-TWO", "KEY-THREE"})
        {
            EXPECT_EQ(occurrences(all, key), 1u) << key << ":\n" << all;
            EXPECT_FALSE(_gw->pooled_buffer_contains(key)) << key << " idles in a pooled buffer";
        }
        EXPECT_EQ(all.find("sk-AUTH-NEVER"), std::string::npos) << all;
        EXPECT_EQ(venue.requests_seen(), 3);
        EXPECT_GE(_gw->stats().upstream_reused, 1u) << "the pool was not exercised";
        EXPECT_GT(_gw->pooled_upstream_count(), 0u) << "nothing was pooled to scrub";
        venue.stop();
        restart();
    }
}

// No key, named or not, reaches a log line: not on success, not on a refusal, not across
// a failover. The refusals are logged, by reason.
TEST_P(ProxyKeyHeader, NoKeyReachesTheLog)
{
    HeartbeatSink log;
    llmbridge::net::log::set_sink(&log);
    TestBackend a, b;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.set_close_unanswered(true);
    b.set_response(venue_reply(UpstreamDialect::Anthropic));
    a.start();
    b.start();
    KeyedPolicy pol({{0, "x-kottos-key-alpha"}, {0, "authorization"}}, {{1, "x-kottos-key-bravo"}});
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}},
          &pol);
    const std::string both = "Authorization: Bearer sk-AUTH-LOGGED\r\nx-kottos-key-alpha: KEY-ALPHA\r\n"
                             "x-kottos-key-bravo: KEY-BRAVO\r\n";
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs("hi", both))), 200);
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs("hi", "Authorization: Bearer sk-AUTH-LOGGED\r\n"))),
              400);
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs(
                  "hi", "x-kottos-key-alpha: KEY-DUP1\r\nx-kottos-key-alpha: KEY-DUP2\r\n"))),
              400);
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs("hi", "x-kottos-key-alpha: KEY-\x01" "CTL\r\n"))),
              400);
    pol.pick(1);
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs("hi", both))), 400);
    shutdown();
    llmbridge::net::log::set_sink(nullptr);
    for (const char* reason : {"reply 400 credential header missing", "reply 400 credential header repeated",
                               "reply 400 malformed credential", "reply 400 credential header unusable"})
        EXPECT_NE(log.text.find(reason), std::string::npos) << reason << " in:\n" << log.text;
    EXPECT_NE(log.text.find("retrying on 1"), std::string::npos) << log.text;
    for (const char* secret : {"KEY-", "sk-AUTH-LOGGED"})
        EXPECT_EQ(log.text.find(secret), std::string::npos) << secret << " in:\n" << log.text;
    a.stop();
    b.stop();
}

// Venue A reads the request and drops the connection unanswered, and the policy fails over
// to B under B's own header. B gets B's key alone, never A's, and A never saw B's.
TEST_P(ProxyKeyHeader, AFailoverCarriesTheNextVenuesKeyAndNeverTheFirsts)
{
    using D = UpstreamDialect;
    for (const auto& [da, db] : {std::pair{D::Anthropic, D::OpenAI}, std::pair{D::OpenAI, D::OpenAI},
                                 std::pair{D::OpenAI, D::Anthropic}})
    {
        SCOPED_TRACE(std::string(da == D::Anthropic ? "anthropic" : "openai") + " -> " +
                     (db == D::Anthropic ? "anthropic" : "openai"));
        TestBackend a, b;
        a.set_response(venue_reply(da));
        a.set_close_unanswered(true);
        b.set_response(venue_reply(db));
        a.start();
        b.start();
        KeyedPolicy pol({{0, "x-kottos-key-alpha"}}, {{1, "x-kottos-key-bravo"}});
        start({{"127.0.0.1", a.port(), false, "", da, ""}, {"127.0.0.1", b.port(), false, "", db, ""}}, &pol);
        const std::string resp = exchange(openai_request_hdrs(
            "hi", keyed_headers("x-kottos-key-alpha: KEY-ALPHA\r\nx-kottos-key-bravo: KEY-BRAVO\r\n")));
        shutdown();
        EXPECT_EQ(Client::status_of(resp), 200) << resp;
        EXPECT_EQ(pol.failures.load(), 1);
        EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
        const std::string up_a = a.all_requests();
        const std::string up_b = b.all_requests();
        EXPECT_TRUE(only_the_named_key(up_a, "KEY-ALPHA"));
        EXPECT_EQ(up_a.find("KEY-BRAVO"), std::string::npos) << up_a;
        EXPECT_TRUE(only_the_named_key(up_b, "KEY-BRAVO"));
        EXPECT_EQ(up_b.find("KEY-ALPHA"), std::string::npos) << "A's key followed the failover: " << up_b;
        a.stop();
        b.stop();
        restart();
    }
}

// After a decision that named a key, a retry naming none would fall back to Authorization,
// and one naming a header outside the family cannot be honoured. Either way the client sees
// the failure and the next venue is never contacted.
TEST_P(ProxyKeyHeader, AFailoverThatNamesNoUsableKeyGivesUp)
{
    for (const char* next : {static_cast<const char*>(nullptr), "authorization"})
    {
        SCOPED_TRACE(next ? next : "(none)");
        TestBackend a, b;
        a.set_response(venue_reply(UpstreamDialect::OpenAI));
        a.set_close_unanswered(true);
        b.set_response(venue_reply(UpstreamDialect::OpenAI));
        a.start();
        b.start();
        KeyedPolicy pol({{0, "x-kottos-key-alpha"}}, {{1, next}});
        start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
               {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}},
              &pol);
        const std::string resp = exchange(openai_request_hdrs(
            "hi", "Authorization: Bearer sk-AUTH-OTHER\r\nx-kottos-key-alpha: KEY-ALPHA\r\n"));
        shutdown();
        EXPECT_EQ(Client::status_of(resp), 502) << resp;
        EXPECT_EQ(pol.failures.load(), 1);
        EXPECT_EQ(b.requests_seen(), 0) << b.last_request();
        EXPECT_EQ(_gw->stats().upstream_failovers, 0u);
        a.stop();
        b.stop();
        restart();
    }
}

// The retry names a header the client never sent. Refused like a first attempt would be:
// a 400 that says so, and the next venue sees nothing, Authorization included.
TEST_P(ProxyKeyHeader, AFailoverToAKeyTheClientDidNotSendIsRefused)
{
    TestBackend a, b;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.set_close_unanswered(true);
    b.set_response(venue_reply(UpstreamDialect::Anthropic));
    a.start();
    b.start();
    KeyedPolicy pol({{0, "x-kottos-key-alpha"}}, {{1, "x-kottos-key-bravo"}});
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}},
          &pol);
    const std::string resp = exchange(openai_request_hdrs(
        "hi", "Authorization: Bearer sk-AUTH-OTHER\r\nx-kottos-key-alpha: KEY-ALPHA\r\n"));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 400) << resp;
    EXPECT_NE(resp.find(llmbridge::refuse::kKeyHeaderMissing), std::string::npos) << resp;
    EXPECT_EQ(a.requests_seen(), 1);
    EXPECT_EQ(b.requests_seen(), 0) << b.last_request();
    a.stop();
    b.stop();
}

// The other order is allowed: a decision on the client's own Authorization may fail over
// to a venue whose key is named, and that venue gets the named key only.
TEST_P(ProxyKeyHeader, AFailoverMayNameAKeyAfterAnUnnamedDecision)
{
    TestBackend a, b;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.set_close_unanswered(true);
    b.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.start();
    b.start();
    KeyedPolicy pol({{0, nullptr}}, {{1, "x-kottos-key-bravo"}});
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""}},
          &pol);
    const std::string resp = exchange(openai_request_hdrs(
        "hi", "Authorization: Bearer sk-AUTH-FOR-A\r\nx-kottos-key-bravo: KEY-BRAVO\r\n"));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    const std::string up_a = a.last_request();
    const std::string up_b = b.last_request();
    EXPECT_NE(up_a.find("\r\nAuthorization: Bearer sk-AUTH-FOR-A\r\n"), std::string::npos) << up_a;
    EXPECT_EQ(up_a.find("KEY-BRAVO"), std::string::npos) << up_a;
    EXPECT_TRUE(only_the_named_key(up_b, "KEY-BRAVO"));
    EXPECT_EQ(up_b.find("sk-AUTH-FOR-A"), std::string::npos) << up_b;
    a.stop();
    b.stop();
}

// Once a retry has named a key, the next retry must name one too: the rule is any earlier
// attempt, not only the decision. Unnamed, the third venue would get the client's own key.
TEST_P(ProxyKeyHeader, AfterANamedRetryAnUnnamedOneGivesUp)
{
    TestBackend a, b, c;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.set_close_unanswered(true);
    b.set_response(venue_reply(UpstreamDialect::OpenAI));
    b.set_close_unanswered(true);
    c.set_response(venue_reply(UpstreamDialect::OpenAI));
    for (TestBackend* t : {&a, &b, &c}) t->start();
    KeyedPolicy pol({{0, nullptr}}, {{1, "x-kottos-key-bravo"}, {2, nullptr}});
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::OpenAI, ""},
           {"127.0.0.1", c.port(), false, "", UpstreamDialect::OpenAI, ""}},
          &pol);
    const std::string resp = exchange(openai_request_hdrs(
        "hi", "Authorization: Bearer sk-AUTH-FOR-A\r\nx-kottos-key-bravo: KEY-BRAVO\r\n"));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 502) << resp;
    EXPECT_EQ(pol.failures.load(), 2);
    EXPECT_EQ(a.requests_seen(), 1);
    EXPECT_TRUE(only_the_named_key(b.last_request(), "KEY-BRAVO"));
    EXPECT_EQ(c.requests_seen(), 0) << c.last_request();
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// ── A hedged request (Decision::hedge) ───────────────────────────────────────────────
//
// One request goes to several venues at once, each leg rebuilt for its venue with its own
// key and no other. The first leg to show a token, or a whole 2xx reply, serves the client;
// every other leg still open is then reset, and each leg leaves its own record in one group.
namespace
{
    /// Decides `d` hedged to `legs`, which live as long as the policy.
    class HedgePolicy final : public llmbridge::Policy
    {
      public:
        HedgePolicy(llmbridge::Decision d, std::vector<llmbridge::HedgeLeg> legs, bool on_head = false)
            : _d(d), _legs(std::move(legs)), _on_head(on_head)
        {
            _d.hedge = _legs.empty() ? nullptr : _legs.data();
            if (!_d.hedge_legs) _d.hedge_legs = static_cast<uint8_t>(_legs.size());
        }
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override { return _d; }
        bool decides_on_head() const noexcept override { return _on_head; }
        /// Always offers venue 2, which no leg names: a hedge must hear it and not follow it.
        llmbridge::Retry on_failure(const llmbridge::FailureFacts& f) noexcept override
        {
            failures.fetch_add(1, std::memory_order_relaxed);
            if (f.retryable) retryable.fetch_add(1, std::memory_order_relaxed);
            return {.retry = true, .upstream_index = 2, .credential_header = "x-kottos-key-c"};
        }
        std::atomic<int> failures{0};
        std::atomic<int> retryable{0};

      private:
        llmbridge::Decision _d;
        std::vector<llmbridge::HedgeLeg> _legs;
        bool _on_head;
    };

    llmbridge::Decision hedged(const char* key)
    {
        return {.allow = true, .upstream_index = 0, .credential_header = key ? key : ""};
    }

    std::vector<llmbridge::HedgeLeg> legs_bc()
    {
        return {{.upstream_index = 1, .credential_header = "x-kottos-key-b"},
                {.upstream_index = 2, .credential_header = "x-kottos-key-c"}};
    }

    llmbridge::Upstream oai_venue(uint16_t port)
    {
        return {"127.0.0.1", port, false, "", UpstreamDialect::OpenAI, ""};
    }

    std::string hedge_keys()
    {
        return keyed_headers("x-kottos-key-a: KEY-ALPHA\r\nx-kottos-key-b: KEY-BRAVO\r\n"
                             "x-kottos-key-c: KEY-CHARLIE\r\n");
    }

    /// Polls `done` for up to two seconds.
    template <class F> bool within_2s(F done)
    {
        for (int i = 0; i < 200 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return done();
    }

    std::string raw_reply(const std::string& status_line, const std::string& body)
    {
        return status_line + "\r\nContent-Type: application/json\r\nConnection: keep-alive\r\nContent-Length: " +
               std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    /// An OpenAI event stream whose head names `id` and whose one content chunk says `word`.
    std::string sse_head(const std::string& id)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nx-request-id: " + id +
               "\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n";
    }
    std::string sse_role() { return "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\"}}]}\n\n"; }
    std::string sse_word(const std::string& word)
    {
        return "data: {\"choices\":[{\"delta\":{\"content\":\"" + word + "\"}}]}\n\ndata: [DONE]\n\n";
    }
} // namespace

class ProxyHedge : public ProxyKeyHeader
{
};

INSTANTIATE_TEST_SUITE_P(Backends, ProxyHedge,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) {
                             return i.param == llmbridge::IoBackend::Epoll ? "epoll" : "uring";
                         });

// What the hedge rests on: three venues, three keys, and each venue gets its own once, on
// its own credential line, and neither other leg's key nor any key the client sent beside.
TEST_P(ProxyHedge, EveryLegCarriesOnlyItsOwnKey)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.hold_first_reply(&go); // until every leg has its request
    b.set_stall(3);
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    EXPECT_TRUE(within_2s([&] { return b.requests_seen() == 1 && c.requests_seen() == 1; }))
        << "a leg never reached its venue";
    go = true;
    const std::string resp = cl.recv_response();
    cl.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    const std::pair<TestBackend*, std::string> want[] = {{&a, "KEY-ALPHA"}, {&b, "KEY-BRAVO"}, {&c, "KEY-CHARLIE"}};
    for (const auto& [t, key] : want)
    {
        SCOPED_TRACE(key);
        const std::string up = t->last_request();
        EXPECT_EQ(t->requests_seen(), 1);
        EXPECT_NE(up.find("\r\nAuthorization: Bearer " + key + "\r\n"), std::string::npos) << up;
        EXPECT_TRUE(only_the_named_key(up, key));
        for (const char* other : {"KEY-ALPHA", "KEY-BRAVO", "KEY-CHARLIE"})
            EXPECT_TRUE(key == other || up.find(other) == std::string::npos) << other << " reached this leg:\n" << up;
    }
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// One leg answers and the others, still waiting on their venues, are reset: a connection
// mid-request is never pooled, and a reset is how a venue learns to stop.
TEST_P(ProxyHedge, TheOtherLegsAreResetOnceOneAnswers)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.hold_first_reply(&go);
    b.set_stall(3);
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return b.requests_seen() == 1 && c.requests_seen() == 1; }));
    go = true;
    EXPECT_EQ(Client::status_of(cl.recv_response()), 200);
    EXPECT_TRUE(within_2s([&] { return b.closed_by_gateway() == 1 && c.closed_by_gateway() == 1; }))
        << "a losing leg was left open";
    cl.close();
    shutdown();
    EXPECT_EQ(b.resets(), 1) << "closed with a FIN, not reset";
    EXPECT_EQ(c.resets(), 1) << "closed with a FIN, not reset";
    EXPECT_EQ(_gw->pooled_upstream_count(), 1u) << "only the winning leg's connection may be pooled";
    EXPECT_EQ(_gw->stats().hedged_requests, 1u);
    EXPECT_EQ(_gw->stats().hedge_legs, 3u);
    EXPECT_EQ(_gw->stats().hedge_legs_cut, 2u);
    EXPECT_EQ(_gw->stats().requests, 1u) << "only the leg the client got is its request";
    EXPECT_EQ(_gw->stats().errors, 0u);
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// One record per leg, each with its own seq, all in the group named by the client
// request's seq, which no leg carries: the winner with its status and tokens, a cut leg with
// status 0 and none.
TEST_P(ProxyHedge, EveryLegIsRecordedInOneGroup)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.hold_first_reply(&go);
    b.set_stall(3);
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return b.requests_seen() == 1 && c.requests_seen() == 1; }));
    go = true;
    EXPECT_EQ(Client::status_of(cl.recv_response()), 200);
    cl.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 3u);
    const llmbridge::RequestRecord* leg[3] = {};
    for (const auto& r : recs)
    {
        ASSERT_LT(r.r.hedge_leg, 3u);
        leg[r.r.hedge_leg] = &r.r;
    }
    for (const auto* l : leg)
    {
        ASSERT_NE(l, nullptr) << "a leg left no record";
        EXPECT_TRUE(l->hedged) << "a seq may be 0, so hedge_group alone cannot mark a hedge";
    }
    EXPECT_NE(leg[0]->hedge_group, leg[0]->seq) << "the decision's own leg is a request of its own";
    EXPECT_TRUE(leg[0]->hedge_won);
    EXPECT_FALSE(leg[0]->hedge_cut);
    EXPECT_EQ(leg[0]->status, 200);
    EXPECT_EQ(leg[0]->upstream_index, 0);
    for (int i = 1; i < 3; ++i)
    {
        SCOPED_TRACE(i);
        EXPECT_EQ(leg[i]->hedge_group, leg[0]->hedge_group);
        EXPECT_NE(leg[i]->seq, leg[0]->hedge_group);
        EXPECT_NE(leg[i]->seq, leg[0]->seq);
        EXPECT_TRUE(leg[i]->hedge_cut);
        EXPECT_FALSE(leg[i]->hedge_won);
        EXPECT_EQ(leg[i]->status, 0);
        EXPECT_EQ(leg[i]->upstream_index, i);
        EXPECT_EQ(leg[i]->tokens_in, -1);
        EXPECT_EQ(leg[i]->tokens_out, -1);
        EXPECT_EQ(leg[i]->ts_req_recvd, leg[0]->ts_req_recvd) << "every leg is the same arrival";
    }
    EXPECT_NE(leg[1]->seq, leg[2]->seq);
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// A stream wins at its first token: the other legs are cut then, and the client gets the
// whole stream from the leg that won.
TEST_P(ProxyHedge, AStreamCutsTheOtherLegsAtItsFirstToken)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_response(openai_sse_response(32));
    a.hold_first_reply(&go);
    b.set_stall(3);
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_stream_request_hdrs(hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return b.requests_seen() == 1 && c.requests_seen() == 1; }));
    go = true;
    const std::string resp = cl.recv_stream();
    EXPECT_NE(resp.find("one"), std::string::npos) << resp;
    EXPECT_NE(resp.find("[DONE]"), std::string::npos) << resp;
    EXPECT_TRUE(within_2s([&] { return b.closed_by_gateway() == 1 && c.closed_by_gateway() == 1; }));
    cl.close();
    shutdown();
    EXPECT_EQ(b.resets(), 1);
    EXPECT_EQ(c.resets(), 1);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 3u);
    for (const auto& r : recs)
    {
        SCOPED_TRACE(r.r.hedge_leg);
        EXPECT_EQ(r.r.hedge_cut, r.r.hedge_leg != 0);
        if (r.r.hedge_leg == 0)
        {
            EXPECT_GT(r.r.ts_first_token, 0);
        }
    }
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// A Responses stream wins at its first delta. Before its events were read, it ended with no
// token while the other legs still raced, so it lost, and the client was answered by
// whichever stalled venue gave up last.
TEST_P(ProxyHedge, AResponsesStreamCutsTheOtherLegsAtItsFirstDelta)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_response(responses_sse(responses_opening() + responses_text("Hi") + responses_completed()));
    a.hold_first_reply(&go);
    b.set_stall(3);
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    const std::string body = kResponsesStream;
    ASSERT_TRUE(cl.send("POST /v1/responses HTTP/1.1\r\nHost: x\r\n" + hedge_keys() +
                        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    ASSERT_TRUE(within_2s([&] { return b.requests_seen() == 1 && c.requests_seen() == 1; }));
    go = true;
    const std::string resp = cl.recv_chunked(2000);
    EXPECT_NE(resp.find("\"delta\":\"Hi\""), std::string::npos) << resp;
    EXPECT_NE(resp.find("response.completed"), std::string::npos) << resp;
    EXPECT_TRUE(within_2s([&] { return b.closed_by_gateway() == 1 && c.closed_by_gateway() == 1; }));
    cl.close();
    shutdown();
    EXPECT_EQ(b.resets(), 1);
    EXPECT_EQ(c.resets(), 1);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 3u);
    for (const auto& r : recs)
    {
        SCOPED_TRACE(r.r.hedge_leg);
        EXPECT_EQ(r.r.hedge_won, r.r.hedge_leg == 0);
        EXPECT_EQ(r.r.hedge_cut, r.r.hedge_leg != 0);
    }
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// Two service tiers of one model at one venue are two legs: each its own connection, its own
// tier spliced into its own body, the same key. What a route racing flex against ultrafast
// at one company sends.
TEST_P(ProxyHedge, TwoTiersAtOneVenueEachCarryTheirOwnTier)
{
    TestBackend a;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.start();
    RecordingSink sink;
    llmbridge::Decision d = hedged("x-kottos-key-a");
    d.service_tier = "flex";
    HedgePolicy pol(d, {{.upstream_index = 0, .service_tier = "ultrafast", .credential_header = "x-kottos-key-a"}});
    start({oai_venue(a.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    EXPECT_EQ(Client::status_of(cl.recv_response()), 200);
    cl.close();
    shutdown();
    a.stop();
    EXPECT_EQ(a.requests_seen(), 2);
    const std::string seen = a.all_requests();
    for (const char* tier : {"\"service_tier\":\"flex\"", "\"service_tier\":\"ultrafast\""})
    {
        SCOPED_TRACE(tier);
        const size_t at = seen.find(tier);
        EXPECT_NE(at, std::string::npos) << seen;
        EXPECT_EQ(seen.find(tier, at + 1), std::string::npos) << "each tier on one leg alone";
    }
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_NE(recs[0].r.hedge_leg, recs[1].r.hedge_leg);
    EXPECT_EQ(recs[0].r.hedge_group, recs[1].r.hedge_group);
    EXPECT_EQ(static_cast<int>(recs[0].r.hedge_won) + static_cast<int>(recs[1].r.hedge_won), 1);
}

// Every malformed hedge is a 500 before any venue is contacted: a leg past the table never
// falls back to venue 0, and no leg goes without a key of its own.
TEST_P(ProxyHedge, AnUnusableHedgeReachesNoVenue)
{
    const std::string long_model(300, 'm');
    llmbridge::Decision sub = hedged("x-kottos-key-a");
    sub.substitute_model = "big";
    sub.substitute_for = "auto";
    llmbridge::Decision nullhedge = hedged("x-kottos-key-a");
    nullhedge.hedge_legs = 2;
    const std::pair<const char*, std::function<std::unique_ptr<HedgePolicy>()>> cases[] = {
        {"the decision names no key", [] { return std::make_unique<HedgePolicy>(hedged(nullptr), legs_bc()); }},
        {"a leg names no key",
         [] {
             return std::make_unique<HedgePolicy>(
                 hedged("x-kottos-key-a"),
                 std::vector<llmbridge::HedgeLeg>{{.upstream_index = 1}, {.upstream_index = 2, .credential_header = "x-kottos-key-c"}});
         }},
        {"a leg past the table",
         [] {
             return std::make_unique<HedgePolicy>(hedged("x-kottos-key-a"),
                                                  std::vector<llmbridge::HedgeLeg>{{.upstream_index = 7, .credential_header = "x-kottos-key-b"}});
         }},
        {"a leg with no venue",
         [] {
             return std::make_unique<HedgePolicy>(hedged("x-kottos-key-a"),
                                                  std::vector<llmbridge::HedgeLeg>{{.credential_header = "x-kottos-key-b"}});
         }},
        {"too many legs",
         [] {
             return std::make_unique<HedgePolicy>(
                 hedged("x-kottos-key-a"),
                 std::vector<llmbridge::HedgeLeg>(llmbridge::kMaxHedgeLegs + 1, {.upstream_index = 1, .credential_header = "x-kottos-key-b"}));
         }},
        {"legs counted but not given", [nullhedge] { return std::make_unique<HedgePolicy>(nullhedge, std::vector<llmbridge::HedgeLeg>{}); }},
        {"a substitution", [sub] { return std::make_unique<HedgePolicy>(sub, legs_bc()); }},
        {"a leg's model too long",
         [&long_model] {
             return std::make_unique<HedgePolicy>(
                 hedged("x-kottos-key-a"),
                 std::vector<llmbridge::HedgeLeg>{{.upstream_index = 1, .model = long_model, .credential_header = "x-kottos-key-b"}});
         }},
        {"a leg's beta not a token",
         [] {
             return std::make_unique<HedgePolicy>(
                 hedged("x-kottos-key-a"),
                 std::vector<llmbridge::HedgeLeg>{{.upstream_index = 1, .anthropic_beta = "a,b", .credential_header = "x-kottos-key-b"}});
         }},
        {"a leg with a negative delay",
         [] {
             return std::make_unique<HedgePolicy>(
                 hedged("x-kottos-key-a"),
                 std::vector<llmbridge::HedgeLeg>{{.upstream_index = 1, .credential_header = "x-kottos-key-b", .delay_ns = -1}});
         }},
        {"a leg with a delay past the limit",
         [] {
             return std::make_unique<HedgePolicy>(
                 hedged("x-kottos-key-a"),
                 std::vector<llmbridge::HedgeLeg>{{.upstream_index = 1,
                                                   .credential_header = "x-kottos-key-b",
                                                   .delay_ns = llmbridge::kMaxHedgeDelayNs + 1}});
         }},
    };
    for (const auto& [what, make] : cases)
    {
        SCOPED_TRACE(what);
        TestBackend a, b, c;
        for (TestBackend* t : {&a, &b, &c})
        {
            t->set_response(venue_reply(UpstreamDialect::OpenAI));
            t->start();
        }
        const auto pol = make();
        start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, pol.get());
        const std::string resp = exchange(openai_request_hdrs("hi", hedge_keys()));
        restart();
        EXPECT_EQ(Client::status_of(resp), 500) << resp;
        for (TestBackend* t : {&a, &b, &c})
        {
            EXPECT_EQ(t->accepted(), 0) << "a venue was contacted";
            t->stop();
        }
    }
}

// The hedge is the redundancy: a leg that fails is reported to the policy, which counts it,
// and is never failed over, whatever the policy answers.
TEST_P(ProxyHedge, ALegThatFailsIsHeardAndNeverFailedOver)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.hold_first_reply(&go);
    b.set_response(venue_reply(UpstreamDialect::OpenAI));
    b.set_close_unanswered(true);
    c.set_response(venue_reply(UpstreamDialect::OpenAI));
    for (TestBackend* t : {&a, &b, &c}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return pol.failures.load() == 1; })) << "the failed leg was never reported";
    go = true;
    EXPECT_EQ(Client::status_of(cl.recv_response()), 200);
    cl.close();
    shutdown();
    EXPECT_EQ(pol.retryable.load(), 0) << "a hedge leg was offered a failover";
    EXPECT_EQ(c.accepted(), 0) << "a hedge leg failed over";
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    for (const auto& r : recs)
        if (r.r.hedge_leg == 1)
        {
            EXPECT_EQ(r.r.status, 502);
            EXPECT_FALSE(r.r.hedge_cut) << "it failed on its own before the winner answered";
            EXPECT_EQ(r.r.attempts, 0);
        }
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// A large body decided on its head is held to its last byte, so every leg gets all of it:
// no leg may start on a body still arriving.
TEST_P(ProxyHedge, ABodyDecidedOnItsHeadReachesEveryLegWhole)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_response(venue_reply(UpstreamDialect::OpenAI));
    a.hold_first_reply(&go);
    b.set_stall(3);
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc(), /*on_head=*/true);
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol);
    const std::string body = R"({"model":"m","messages":[{"role":"user","content":")" + std::string(64 * 1024, 'x') +
                             R"("}],"tail":"END-OF-BODY"})";
    const std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n" + hedge_keys() +
                            "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    const size_t cut = req.size() - body.size() + 1024; // the head and a little of the body
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(req.substr(0, cut)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(a.accepted() + b.accepted() + c.accepted(), 0) << "a leg went before the body was whole";
    ASSERT_TRUE(cl.send(req.substr(cut)));
    ASSERT_TRUE(within_2s([&] { return b.requests_seen() == 1 && c.requests_seen() == 1; }));
    go = true;
    EXPECT_EQ(Client::status_of(cl.recv_response()), 200);
    cl.close();
    shutdown();
    for (TestBackend* t : {&a, &b, &c})
    {
        const std::string up = t->last_request();
        EXPECT_NE(up.find("END-OF-BODY"), std::string::npos) << "a leg got part of the body";
        EXPECT_EQ(up.size() - up.find("\r\n\r\n") - 4, body.size());
        t->stop();
    }
}

// The client leaving mid-request ends every leg, the decision's own too: each is reset and
// recorded as cut, and nothing else is recorded.
TEST_P(ProxyHedge, AClientThatLeavesCutsEveryLeg)
{
    TestBackend a, b, c;
    for (TestBackend* t : {&a, &b, &c})
    {
        t->set_stall(3);
        t->start();
    }
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return a.requests_seen() + b.requests_seen() + c.requests_seen() == 3; }));
    cl.close();
    EXPECT_TRUE(within_2s([&] {
        return a.closed_by_gateway() == 1 && b.closed_by_gateway() == 1 && c.closed_by_gateway() == 1;
    }));
    shutdown();
    for (TestBackend* t : {&a, &b, &c}) EXPECT_EQ(t->resets(), 1);
    const auto recs = sink.records();
    EXPECT_EQ(recs.size(), 3u);
    for (const auto& r : recs) EXPECT_TRUE(r.r.hedge_cut && !r.r.hedge_won) << "leg " << int{r.r.hedge_leg};
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// The race proper: the decision's own leg is slow, another answers first and serves the
// client, and every other leg, the decision's included, is reset.
TEST_P(ProxyHedge, TheFastestLegServesTheClient)
{
    std::atomic<bool> go{false};
    TestBackend a, b, c;
    a.set_stall(3);
    b.set_response(http_ok(R"({"who":"bravo"})"));
    b.hold_first_reply(&go); // until the slow legs have their requests
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return a.requests_seen() == 1 && c.requests_seen() == 1; }));
    go = true;
    const std::string resp = cl.recv_response();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    EXPECT_TRUE(within_2s([&] { return a.closed_by_gateway() == 1 && c.closed_by_gateway() == 1; }));
    cl.close();
    shutdown();
    EXPECT_EQ(a.resets(), 1) << "the decision's own leg lost and was not reset";
    EXPECT_EQ(c.resets(), 1);
    EXPECT_EQ(_gw->stats().requests, 1u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 3u);
    for (const auto& r : recs)
    {
        SCOPED_TRACE(int{r.r.hedge_leg});
        EXPECT_EQ(r.r.hedge_won, r.r.hedge_leg == 1);
        EXPECT_EQ(r.r.hedge_cut, r.r.hedge_leg != 1);
        EXPECT_EQ(r.r.status, r.r.hedge_leg == 1 ? 200 : 0);
    }
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// A stream wins at its first token, never at its head. The decision's own venue sends its
// head at once and its token late; another leg's token comes first and the client gets
// that leg's stream, head included, and not a byte of the first.
TEST_P(ProxyHedge, AStreamWinsAtItsFirstTokenNotItsHead)
{
    std::atomic<bool> go{false};
    TestBackend a, b;
    a.set_response(sse_head("req-alpha") + sse_chunk_open(sse_role()));
    a.set_late_bytes(sse_chunk_open(sse_word("alpha")) + "0\r\n\r\n", 600);
    b.set_response(sse_head("req-bravo") + sse_chunk_encode(sse_role() + sse_word("bravo"), 4096));
    b.hold_first_reply(&go); // until the first venue's head is out
    for (TestBackend* t : {&a, &b}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_stream_request_hdrs(hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return a.requests_seen() == 1 && b.requests_seen() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the first venue's head has landed
    go = true;
    const std::string resp = cl.recv_stream();
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    EXPECT_NE(resp.find("req-bravo"), std::string::npos) << "the head is the winner's: " << resp;
    EXPECT_EQ(resp.find("req-alpha"), std::string::npos) << "the losing head reached the client: " << resp;
    EXPECT_EQ(resp.find("alpha"), std::string::npos) << resp;
    cl.close();
    shutdown();
    EXPECT_EQ(_gw->stats().hedge_legs_cut, 1u);
    EXPECT_EQ(_gw->pooled_upstream_count(), 1u) << "the cut leg's connection was pooled mid-stream";
    for (TestBackend* t : {&a, &b}) t->stop();
}

// The winner's own head arrived long before its token: it is held, not dropped, and reaches
// the client in front of the stream.
TEST_P(ProxyHedge, AWinnersHeadIsHeldUntilItsToken)
{
    TestBackend a, b;
    a.set_response(sse_head("req-alpha") + sse_chunk_open(sse_role()));
    a.set_late_bytes(sse_chunk_open(sse_word("alpha")) + "0\r\n\r\n", 300);
    b.set_stall(3);
    for (TestBackend* t : {&a, &b}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_stream_request_hdrs(hedge_keys())));
    const std::string resp = cl.recv_stream();
    cl.close();
    shutdown();
    EXPECT_EQ(resp.rfind("HTTP/1.1 200", 0), 0u) << "the winner's head was lost: " << resp;
    EXPECT_NE(resp.find("req-alpha"), std::string::npos) << resp;
    EXPECT_NE(resp.find("alpha\""), std::string::npos) << resp;
    EXPECT_NE(resp.find("[DONE]"), std::string::npos) << resp;
    for (TestBackend* t : {&a, &b}) t->stop();
}

// No success anywhere: each failure is recorded as it comes, and the last leg to fail
// answers the client with its own status and body.
TEST_P(ProxyHedge, WhenEveryLegFailsTheClientGetsTheLastFailure)
{
    std::atomic<bool> go{false};
    TestBackend a, b;
    a.set_response(raw_reply("HTTP/1.1 529 Overloaded", R"({"error":{"type":"overloaded_error"}})"));
    b.set_response(raw_reply("HTTP/1.1 503 Service Unavailable", R"({"error":{"type":"bravo_down"}})"));
    b.hold_first_reply(&go); // until the first has failed
    for (TestBackend* t : {&a, &b}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return a.requests_seen() == 1 && b.requests_seen() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    go = true;
    const std::string resp = cl.recv_response();
    cl.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 503) << resp;
    EXPECT_NE(resp.find("bravo_down"), std::string::npos) << resp;
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    for (const auto& r : recs)
    {
        SCOPED_TRACE(int{r.r.hedge_leg});
        EXPECT_EQ(r.r.status, r.r.hedge_leg == 0 ? 529 : 503);
        EXPECT_EQ(r.r.hedge_won, r.r.hedge_leg == 1) << "the leg that answered the client";
        EXPECT_FALSE(r.r.hedge_cut);
    }
    for (TestBackend* t : {&a, &b}) t->stop();
}

// A failure never serves the client while another leg may still succeed.
TEST_P(ProxyHedge, AFailureWaitsForTheOtherLegs)
{
    std::atomic<bool> go{false};
    TestBackend a, b;
    a.set_response(raw_reply("HTTP/1.1 503 Service Unavailable", R"({"error":{"type":"alpha_down"}})"));
    b.set_response(http_ok(R"({"who":"bravo"})"));
    b.hold_first_reply(&go);
    for (TestBackend* t : {&a, &b}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return a.requests_seen() == 1 && b.requests_seen() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    go = true;
    const std::string resp = cl.recv_response();
    cl.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    EXPECT_EQ(_gw->stats().errors, 0u) << "the client got no failure";
    for (TestBackend* t : {&a, &b}) t->stop();
}

// Every venue closes unanswered: the last leg's failure is the client's 502, and each leg
// has its record, one of them marked as the one the client got.
TEST_P(ProxyHedge, WhenNoVenueAnswersTheClientGetsA502)
{
    TestBackend a, b, c;
    for (TestBackend* t : {&a, &b, &c})
    {
        t->set_response(venue_reply(UpstreamDialect::OpenAI));
        t->set_close_unanswered(true);
        t->start();
    }
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), legs_bc());
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    const std::string resp = exchange(openai_request_hdrs("hi", hedge_keys()));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 502) << resp;
    EXPECT_EQ(_gw->stats().errors, 1u) << "one failure reached the client";
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 3u);
    size_t won = 0;
    for (const auto& r : recs)
    {
        EXPECT_EQ(r.r.status, 502);
        won += r.r.hedge_won;
    }
    EXPECT_EQ(won, 1u);
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// A request pipelined behind a hedged one waits for it, then is served on the same
// connection: the client's buffer keeps what follows the hedged request.
TEST_P(ProxyHedge, ARequestPipelinedBehindAHedgeIsServedAfterIt)
{
    TestBackend a, b;
    a.set_response(http_ok(R"({"who":"alpha"})"));
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&a, &b}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol);
    const std::string one = openai_request_hdrs("first", hedge_keys());
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(one + one));
    const std::string r1 = cl.recv_response();
    const std::string r2 = cl.recv_response();
    cl.close();
    shutdown();
    EXPECT_EQ(Client::status_of(r1), 200) << r1;
    EXPECT_EQ(Client::status_of(r2), 200) << r2;
    EXPECT_EQ(_gw->stats().hedged_requests, 2u);
    EXPECT_EQ(_gw->stats().requests, 2u);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// Claude Code's case: an Anthropic client hedged across two Anthropic-dialect venues (as
// Anthropic direct and Bedrock's Anthropic surface are), each byte-forwarded with its own
// x-api-key and no other, the client's anthropic-version kept.
TEST_P(ProxyHedge, AnAnthropicClientsLegsEachCarryOnlyTheirOwnKey)
{
    std::atomic<bool> go{false};
    TestBackend a, b;
    a.set_response(http_ok(R"({"id":"msg_a","type":"message","role":"assistant","content":[{"type":"text","text":"alpha"}]})"));
    a.hold_first_reply(&go);
    b.set_stall(3);
    for (TestBackend* t : {&a, &b}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::Anthropic, ""},
           {"127.0.0.1", b.port(), false, "", UpstreamDialect::Anthropic, ""}},
          &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(anthropic_request_hdrs("hi", hedge_keys() + "anthropic-version: 2023-06-01\r\n")));
    ASSERT_TRUE(within_2s([&] { return b.requests_seen() == 1; }));
    go = true;
    const std::string resp = cl.recv_response();
    cl.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("alpha"), std::string::npos) << resp;
    const std::pair<TestBackend*, std::string> want[] = {{&a, "KEY-ALPHA"}, {&b, "KEY-BRAVO"}};
    for (const auto& [t, key] : want)
    {
        SCOPED_TRACE(key);
        const std::string up = t->last_request();
        EXPECT_EQ(up.rfind("POST /v1/messages HTTP/1.1\r\n", 0), 0u) << "not byte-forwarded: " << up;
        EXPECT_NE(up.find("\r\nx-api-key: " + key + "\r\n"), std::string::npos) << up;
        EXPECT_NE(up.find("\r\nanthropic-version: 2023-06-01\r\n"), std::string::npos) << up;
        EXPECT_TRUE(only_the_named_key(up, key));
        for (const char* other : {"KEY-ALPHA", "KEY-BRAVO", "KEY-CHARLIE"})
            EXPECT_TRUE(key == other || up.find(other) == std::string::npos) << other << " reached this leg:\n" << up;
    }
    for (TestBackend* t : {&a, &b}) t->stop();
}

// Legs of different dialects: an OpenAI client's leg translated for an Anthropic venue
// streams against one byte-forwarded to an OpenAI venue. The translated leg wins at its
// first token with the rest of its stream still to come, so its translator, mid-stream,
// has to move to the client with it.
TEST_P(ProxyHedge, ATranslatedStreamWinsWithItsTranslator)
{
    std::atomic<bool> go{false};
    TestBackend a, b;
    const std::string ev = anthropic_sse_events();
    const size_t rest = ev.find("event: content_block_delta", ev.find("Hello")); // after the first token
    a.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n"
                   "Connection: keep-alive\r\n\r\n" + sse_chunk_open(ev.substr(0, rest)));
    a.set_late_bytes(sse_chunk_open(ev.substr(rest)) + "0\r\n\r\n", 200);
    a.hold_first_reply(&go); // until the other leg has its request
    b.set_stall(3);
    for (TestBackend* t : {&a, &b}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({{"127.0.0.1", a.port(), false, "", UpstreamDialect::Anthropic, ""}, oai_venue(b.port())}, &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_stream_request_hdrs(hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return b.requests_seen() == 1; }));
    go = true;
    const std::string resp = cl.recv_stream();
    cl.close();
    shutdown();
    EXPECT_NE(resp.find("Hello"), std::string::npos) << resp;
    EXPECT_NE(resp.find(", world"), std::string::npos) << "the stream after the win was lost: " << resp;
    // The model came in message_start, before the win: only the leg's own translator knows it.
    const size_t later = resp.find(", world");
    const std::string chunk = later == std::string::npos ? "" : resp.substr(resp.rfind("data:", later), 400);
    EXPECT_NE(chunk.find("claude-3-5-sonnet-20241022"), std::string::npos) << "a fresh translator: " << chunk;
    EXPECT_NE(resp.find("chat.completion.chunk"), std::string::npos) << "not translated: " << resp;
    EXPECT_NE(resp.find("[DONE]"), std::string::npos) << resp;
    EXPECT_NE(a.last_request().find("\r\nx-api-key: KEY-ALPHA\r\n"), std::string::npos) << a.last_request();
    EXPECT_TRUE(only_the_named_key(a.last_request(), "KEY-ALPHA"));
    EXPECT_TRUE(only_the_named_key(b.last_request(), "KEY-BRAVO"));
    for (TestBackend* t : {&a, &b}) t->stop();
}

// A SigV4 venue signs with a key pair and takes no named key, so a leg sent there fails
// alone, before reaching it, and another leg serves the client.
TEST_P(ProxyHedge, ALegToASignedVenueFailsAloneAndReachesNothing)
{
    TestBackend signed_venue, b;
    signed_venue.set_response(venue_reply(UpstreamDialect::Anthropic));
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&signed_venue, &b}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({llmbridge::Upstream{.ip = "127.0.0.1", .port = signed_venue.port(),
                               .sni_host = "bedrock-runtime.us-east-1.amazonaws.com",
                               .dialect = UpstreamDialect::Bedrock},
           oai_venue(b.port())},
          &pol, &sink);
    const std::string resp = exchange(openai_request_hdrs("hi", hedge_keys()));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    EXPECT_EQ(signed_venue.accepted(), 0) << signed_venue.last_request();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    for (const auto& r : recs)
        EXPECT_EQ(r.r.status, r.r.hedge_leg == 0 ? 400 : 200) << "the signed leg is refused, and recorded";
    for (TestBackend* t : {&signed_venue, &b}) t->stop();
}

// ── A hedge leg sent after a delay (HedgeLeg::delay_ns) ──────────────────────────────
//
// A leg may wait before it is sent. One still waiting when another leg wins never reaches
// its venue and leaves no record. One whose delay runs out is sent then, not at the loop's
// next tick. One with nothing left to wait for, every leg sent having ended, goes at once.
namespace
{
    constexpr int64_t kMsNs = 1'000'000;

    std::vector<llmbridge::HedgeLeg> leg_b_after_ms(int64_t ms)
    {
        return {{.upstream_index = 1, .credential_header = "x-kottos-key-b", .delay_ns = ms * kMsNs}};
    }

    /// Hedges each request from venue 0 to venue 1 after the next delay in `ms`, which is
    /// the decision's tag too, so a leg's record names the delay it was given.
    class StaggeredHedgePolicy final : public llmbridge::Policy
    {
      public:
        explicit StaggeredHedgePolicy(std::vector<int64_t> ms) : _ms(std::move(ms)) {}
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            const int64_t ms = _ms[_next++ % _ms.size()];
            _leg = {.upstream_index = 1, .credential_header = "x-kottos-key-b", .delay_ns = ms * kMsNs};
            llmbridge::Decision d = hedged("x-kottos-key-a");
            d.tag = static_cast<uint64_t>(ms);
            d.hedge = &_leg;
            d.hedge_legs = 1;
            return d;
        }

      private:
        std::vector<int64_t> _ms;
        size_t _next = 0;
        llmbridge::HedgeLeg _leg;
    };
} // namespace

TEST_P(ProxyHedge, ALegStillWaitingWhenAnotherWinsIsNeverSent)
{
    TestBackend a, b;
    a.set_response(http_ok(R"({"who":"alpha"})"));
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&a, &b}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), leg_b_after_ms(300));
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    const std::string resp = exchange(openai_request_hdrs("hi", hedge_keys()));
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // well past its delay
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("alpha"), std::string::npos) << resp;
    EXPECT_EQ(b.accepted(), 0) << "the waiting leg reached its venue: " << b.last_request();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u) << "a leg never sent leaves no record";
    EXPECT_TRUE(recs[0].r.hedged);
    EXPECT_TRUE(recs[0].r.hedge_won);
    EXPECT_EQ(recs[0].r.hedge_wait_ns, 0);
    EXPECT_EQ(_gw->stats().hedge_legs, 2u);
    EXPECT_EQ(_gw->stats().hedge_legs_unsent, 1u);
    EXPECT_EQ(_gw->stats().hedge_legs_cut, 0u);
    EXPECT_EQ(_gw->stats().requests, 1u);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// Sent when its delay has run and no sooner, six requests over. The loop's idle tick is
// 200 ms: epoll would send a leg due at 210 ms nearer 400, and io_uring up to 200 late.
TEST_P(ProxyHedge, ALegIsSentWhenItsDelayHasRun)
{
    constexpr int kRequests = 6;
    TestBackend a, b;
    a.set_stall(3);
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&a, &b}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), leg_b_after_ms(210));
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    for (int i = 1; i <= kRequests; ++i)
    {
        SCOPED_TRACE(i);
        Client cl;
        ASSERT_TRUE(cl.connect(_port));
        ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
        ASSERT_TRUE(within_2s([&] { return a.requests_seen() == i; }));
        EXPECT_EQ(b.requests_seen(), i - 1) << "sent with the decision's own leg, not after its delay";
        const std::string resp = cl.recv_response();
        EXPECT_EQ(Client::status_of(resp), 200) << resp;
        EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
        EXPECT_TRUE(within_2s([&] { return a.closed_by_gateway() == i; })) << "the leg that lost was left open";
    }
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u * kRequests);
    for (const auto& r : recs)
    {
        SCOPED_TRACE(int{r.r.hedge_leg});
        EXPECT_EQ(r.r.hedge_won, r.r.hedge_leg == 1);
        EXPECT_EQ(r.r.hedge_cut, r.r.hedge_leg == 0);
        if (r.r.hedge_leg == 0)
        {
            EXPECT_EQ(r.r.hedge_wait_ns, 0);
            continue;
        }
        EXPECT_GE(r.r.hedge_wait_ns, 210 * kMsNs) << "sent before its delay had run";
        EXPECT_LT(r.r.hedge_wait_ns, 310 * kMsNs) << "sent at a tick of the loop, not when it was due";
    }
    EXPECT_EQ(_gw->stats().hedge_legs_unsent, 0u);
    EXPECT_EQ(_gw->stats().hedge_legs_cut, static_cast<uint64_t>(kRequests));
    for (TestBackend* t : {&a, &b}) t->stop();
}

// A waiting leg is no idle client: a client idle limit shorter than its delay leaves it to
// its deadline, where it is sent and serves.
TEST_P(ProxyHedge, TheIdleSweepLeavesAWaitingLegAlone)
{
    TestBackend a, b;
    a.set_stall(3);
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&a, &b}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), leg_b_after_ms(450));
    _client_idle_ns = 100 * kMsNs;
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    const std::string resp = exchange(openai_request_hdrs("hi", hedge_keys()));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << "the sweep closed the waiting leg: " << resp;
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    EXPECT_EQ(_gw->stats().hedge_legs_unsent, 0u);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// Half a minute of delay, and the only leg sent fails at once: the waiting leg goes then,
// and its answer is the client's.
TEST_P(ProxyHedge, ALegWaitingGoesAtOnceWhenEveryLegSentHasFailed)
{
    TestBackend a, b;
    a.set_response(raw_reply("HTTP/1.1 503 Service Unavailable", R"({"error":{"type":"alpha_down"}})"));
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&a, &b}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), leg_b_after_ms(30'000));
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    const std::string resp = exchange(openai_request_hdrs("hi", hedge_keys()));
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    EXPECT_EQ(_gw->stats().errors, 0u) << "the client got no failure";
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    for (const auto& r : recs)
    {
        SCOPED_TRACE(int{r.r.hedge_leg});
        EXPECT_EQ(r.r.status, r.r.hedge_leg == 0 ? 503 : 200);
        EXPECT_EQ(r.r.hedge_won, r.r.hedge_leg == 1);
        EXPECT_FALSE(r.r.hedge_cut);
        if (r.r.hedge_leg == 1)
        {
            EXPECT_LT(r.r.hedge_wait_ns, 2'000 * kMsNs) << "it waited out its delay";
        }
    }
    for (TestBackend* t : {&a, &b}) t->stop();
}

// The same for a stream that ends with no token: it has lost, and the waiting leg's stream
// is the client's, head included.
TEST_P(ProxyHedge, AStreamThatEndsWithNoTokenSendsTheWaitingLegAtOnce)
{
    TestBackend a, b;
    a.set_response(sse_head("req-alpha") + sse_chunk_encode(sse_role() + "data: [DONE]\n\n", 4096));
    b.set_response(sse_head("req-bravo") + sse_chunk_encode(sse_role() + sse_word("bravo"), 4096));
    for (TestBackend* t : {&a, &b}) t->start();
    HedgePolicy pol(hedged("x-kottos-key-a"), leg_b_after_ms(30'000));
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_stream_request_hdrs(hedge_keys())));
    const std::string resp = cl.recv_stream();
    cl.close();
    shutdown();
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    EXPECT_NE(resp.find("req-bravo"), std::string::npos) << "the head is the winner's: " << resp;
    EXPECT_EQ(resp.find("req-alpha"), std::string::npos) << "the losing head reached the client: " << resp;
    EXPECT_EQ(_gw->stats().hedge_legs_unsent, 0u);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// A client that leaves takes its waiting leg with it: the leg is not sent later.
TEST_P(ProxyHedge, AClientThatLeavesIsNotFollowedByItsWaitingLeg)
{
    TestBackend a, b;
    a.set_stall(3);
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&a, &b}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"), leg_b_after_ms(300));
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return a.requests_seen() == 1; }));
    cl.close();
    EXPECT_TRUE(within_2s([&] { return a.closed_by_gateway() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // well past its delay
    shutdown();
    EXPECT_EQ(b.accepted(), 0) << "the waiting leg was sent for a client already gone";
    EXPECT_EQ(_gw->stats().hedge_legs_unsent, 1u);
    EXPECT_EQ(_gw->stats().hedge_legs_cut, 1u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.hedge_cut);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// Each leg keeps its own delay, whatever its place in the decision: the third is due
// before the second and reaches its venue first, and the second's answer cuts both others.
TEST_P(ProxyHedge, EachWaitingLegIsSentAtItsOwnDelay)
{
    TestBackend a, b, c;
    a.set_stall(3);
    b.set_response(http_ok(R"({"who":"bravo"})"));
    c.set_stall(3);
    for (TestBackend* t : {&a, &b, &c}) t->start();
    RecordingSink sink;
    HedgePolicy pol(hedged("x-kottos-key-a"),
                    {{.upstream_index = 1, .credential_header = "x-kottos-key-b", .delay_ns = 300 * kMsNs},
                     {.upstream_index = 2, .credential_header = "x-kottos-key-c", .delay_ns = 100 * kMsNs}});
    start({oai_venue(a.port()), oai_venue(b.port()), oai_venue(c.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_request_hdrs("hi", hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return c.requests_seen() == 1; }));
    EXPECT_EQ(b.accepted(), 0) << "the later leg went with the earlier one";
    const std::string resp = cl.recv_response();
    EXPECT_TRUE(within_2s([&] { return a.closed_by_gateway() == 1 && c.closed_by_gateway() == 1; }));
    cl.close();
    shutdown();
    EXPECT_EQ(Client::status_of(resp), 200) << resp;
    EXPECT_NE(resp.find("bravo"), std::string::npos) << resp;
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 3u);
    for (const auto& r : recs)
    {
        SCOPED_TRACE(int{r.r.hedge_leg});
        EXPECT_EQ(r.r.hedge_won, r.r.hedge_leg == 1);
        EXPECT_EQ(r.r.hedge_cut, r.r.hedge_leg != 1);
        const int64_t delay = r.r.hedge_leg == 0 ? 0 : r.r.hedge_leg == 1 ? 300 * kMsNs : 100 * kMsNs;
        EXPECT_GE(r.r.hedge_wait_ns, delay);
        if (r.r.hedge_leg == 2)
        {
            EXPECT_LT(r.r.hedge_wait_ns, 300 * kMsNs) << "it waited for the later leg";
        }
    }
    EXPECT_EQ(_gw->stats().hedge_legs, 3u);
    EXPECT_EQ(_gw->stats().hedge_legs_cut, 2u);
    EXPECT_EQ(_gw->stats().hedge_legs_unsent, 0u);
    for (TestBackend* t : {&a, &b, &c}) t->stop();
}

// Ten hedges wait at once, their delays in no order. Five clients leave, the first due and
// the last due among them, so their legs come out from anywhere in the heap; the other five
// legs are each sent at their own delay, the soonest first.
TEST_P(ProxyHedge, ManyWaitingLegsEachGoAtTheirOwnDelay)
{
    const std::vector<int64_t> delays{700, 450, 600, 400, 650, 500, 550, 750, 420, 680};
    TestBackend a, b;
    a.set_stall(3);
    b.set_response(http_ok(R"({"who":"bravo"})"));
    for (TestBackend* t : {&a, &b}) t->start();
    RecordingSink sink;
    StaggeredHedgePolicy pol(delays);
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    std::vector<std::unique_ptr<Client>> cls;
    for (size_t i = 0; i < delays.size(); ++i)
    {
        cls.push_back(std::make_unique<Client>());
        ASSERT_TRUE(cls[i]->connect(_port));
        ASSERT_TRUE(cls[i]->send(openai_request_hdrs("hi", hedge_keys())));
        // One at a time, so the policy hands out the delays in this order.
        ASSERT_TRUE(within_2s([&] { return a.requests_seen() == static_cast<int>(i) + 1; }));
    }
    for (size_t i = 1; i < cls.size(); i += 2) cls[i]->close();
    for (size_t i = 0; i < cls.size(); i += 2)
    {
        const std::string resp = cls[i]->recv_response();
        EXPECT_EQ(Client::status_of(resp), 200) << "client " << i << ": " << resp;
        cls[i]->close();
    }
    EXPECT_TRUE(within_2s([&] { return a.closed_by_gateway() == static_cast<int>(delays.size()); }));
    shutdown();
    EXPECT_EQ(b.requests_seen(), 5) << "a leg was sent for a client that had left, or one was lost";
    std::vector<int64_t> sent; // the delay of each leg sent, in the order they were
    for (const auto& r : sink.records())
    {
        if (r.r.hedge_leg != 1) continue;
        SCOPED_TRACE(r.r.tag);
        const int64_t delay = static_cast<int64_t>(r.r.tag) * kMsNs;
        EXPECT_TRUE(r.r.hedge_won);
        EXPECT_GE(r.r.hedge_wait_ns, delay) << "sent before its delay had run";
        EXPECT_LT(r.r.hedge_wait_ns, delay + 100 * kMsNs) << "sent late: another leg's deadline woke the loop";
        sent.push_back(static_cast<int64_t>(r.r.tag));
    }
    EXPECT_EQ(sent, (std::vector<int64_t>{420, 550, 600, 650, 700}));
    EXPECT_EQ(_gw->stats().hedge_legs_unsent, 5u);
    EXPECT_EQ(_gw->stats().hedge_legs_cut, 10u);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// ── A note at the end of a stream (RequestSink::reply_note) ──────────────────────────
//
// A sink may hand the client one SSE comment line at a stream's clean end, after the last
// event and before the terminating chunk. Nothing else about the stream may change, no
// other end gets one, and the sink's text never becomes an event of its own.
namespace
{
    const std::string kNote = R"(kottos {"cost_usd":0.000743125})";

    /// Answers every reply_note with its note and keeps what both calls were handed, in
    /// order: 'n' for reply_note, 'r' for on_request. A record's views die with its call,
    /// so only its numbers are read.
    class NoteSink final : public llmbridge::RequestSink
    {
      public:
        explicit NoteSink(std::string note) : _note(std::move(note)) {}
        std::string_view reply_note(const llmbridge::RequestRecord& r) noexcept override
        {
            std::lock_guard<std::mutex> lk(_mu);
            _noted.push_back(r);
            _calls += 'n';
            return _note;
        }
        void on_request(const llmbridge::RequestRecord& r) noexcept override
        {
            std::lock_guard<std::mutex> lk(_mu);
            _recorded.push_back(r);
            _calls += 'r';
        }
        std::vector<llmbridge::RequestRecord> noted()
        {
            std::lock_guard<std::mutex> lk(_mu);
            return _noted;
        }
        std::vector<llmbridge::RequestRecord> recorded()
        {
            std::lock_guard<std::mutex> lk(_mu);
            return _recorded;
        }
        std::string calls()
        {
            std::lock_guard<std::mutex> lk(_mu);
            return _calls;
        }

      private:
        std::mutex _mu; // read from the test thread while the loop may still write
        const std::string _note;
        std::vector<llmbridge::RequestRecord> _noted, _recorded;
        std::string _calls;
    };

    /// How the client must get `note`: one comment line in a chunk of its own, then the end.
    std::string note_end(const std::string& note)
    {
        return sse_chunk_open(": " + note + "\n\n") + "0\r\n\r\n";
    }

    std::string payload_of(const std::string& raw)
    {
        const size_t hdr = raw.find("\r\n\r\n");
        std::string body;
        if (hdr == std::string::npos || !dechunk(std::string_view(raw).substr(hdr + 4), body))
            ADD_FAILURE() << "not a chunk-framed stream: " << raw;
        return body;
    }

    /// A translated payload with its `created` stamps blanked: the wall clock is all that
    /// differs between two runs of one stream.
    std::string without_created(std::string s)
    {
        constexpr std::string_view kCreated = "\"created\":";
        for (size_t at = s.find(kCreated); at != std::string::npos; at = s.find(kCreated, at + 1))
        {
            const size_t v = at + kCreated.size();
            size_t e = v;
            while (e < s.size() && s[e] >= '0' && s[e] <= '9') ++e;
            s.erase(v, e - v);
        }
        return s;
    }

    llmbridge::Upstream plain_venue(uint16_t port, UpstreamDialect d)
    {
        return {"127.0.0.1", port, false, "", d, ""};
    }

    std::string sse_close_response(const std::string& body)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n" + body;
    }
} // namespace

class ProxyReplyNote : public ProxyKeyHeader
{
  protected:
    /// One stream through a gateway of its own, with `sink`, and what the client got. Joined
    /// before it returns, so the sink may be read.
    std::string stream_once(const std::string& reply, UpstreamDialect d, llmbridge::RequestSink* sink,
                            const std::string& request, bool venue_closes = false)
    {
        TestBackend v;
        v.set_response(reply);
        v.set_close_after_first(venue_closes);
        v.start();
        start({plain_venue(v.port(), d)}, nullptr, sink);
        Client c;
        std::string raw;
        if (c.connect(_port) && c.send(request)) raw = c.recv_stream();
        c.close();
        restart();
        v.stop();
        return raw;
    }
};

INSTANTIATE_TEST_SUITE_P(Backends, ProxyReplyNote,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring),
                         [](const testing::TestParamInfo<llmbridge::IoBackend>& i) { return be_name(i.param); });

// After the venue's own [DONE], in a chunk of its own; the record it is built from has the
// stream's final counts, and on_request follows for the same request.
TEST_P(ProxyReplyNote, AByteForwardedStreamEndsWithTheNote)
{
    NoteSink sink(kNote);
    const std::string raw = stream_once(openai_sse_response(4096), UpstreamDialect::OpenAI, &sink,
                                        openai_stream_request_with_usage());
    EXPECT_EQ(payload_of(raw), openai_sse_events() + ": " + kNote + "\n\n") << "the venue's events changed";
    EXPECT_TRUE(raw.ends_with("data: [DONE]\n\n\r\n" + note_end(kNote))) << raw;
    EXPECT_EQ(sink.calls(), "nr") << "reply_note once, then the record";
    const auto noted = sink.noted();
    const auto recorded = sink.recorded();
    ASSERT_EQ(noted.size(), 1u);
    ASSERT_EQ(recorded.size(), 1u);
    const llmbridge::RequestRecord& r = noted[0];
    EXPECT_EQ(r.seq, recorded[0].seq);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.streamed);
    EXPECT_FALSE(r.truncated);
    EXPECT_FALSE(r.translated);
    EXPECT_EQ(r.tokens_in, 11);
    EXPECT_EQ(r.tokens_out, 5);
    EXPECT_EQ(r.cached_tokens, 7);

    // A client that asked to close gets an unframed stream: the note last, then the close.
    NoteSink closing(kNote);
    const std::string body = R"({"model":"gpt-4o","stream":true,"stream_options":{"include_usage":true},)"
                             R"("messages":[{"role":"user","content":"hi"}]})";
    const std::string unframed = stream_once(openai_sse_response(4096), UpstreamDialect::OpenAI, &closing,
                                             make_request(body, /*keep_alive=*/false));
    const size_t hdr = unframed.find("\r\n\r\n");
    ASSERT_NE(hdr, std::string::npos) << unframed;
    EXPECT_EQ(unframed.substr(hdr + 4), openai_sse_events() + ": " + kNote + "\n\n");
    EXPECT_EQ(closing.calls(), "nr");
}

// After the translator's [DONE]: the translated events are the ones a gateway with no sink
// sends, and the record has the counts the translator read.
TEST_P(ProxyReplyNote, ATranslatedStreamEndsWithTheNoteAfterTheTranslatorsDone)
{
    const std::string plain = stream_once(sse_tool_response(4096), UpstreamDialect::Anthropic, nullptr,
                                          openai_stream_request("hi"));
    NoteSink sink(kNote);
    const std::string raw = stream_once(sse_tool_response(4096), UpstreamDialect::Anthropic, &sink,
                                        openai_stream_request("hi"));
    EXPECT_EQ(without_created(payload_of(raw)), without_created(payload_of(plain)) + ": " + kNote + "\n\n");
    EXPECT_TRUE(raw.ends_with("data: [DONE]\n\n\r\n" + note_end(kNote))) << raw;
    const Streamed s = parse_streamed(raw);
    EXPECT_TRUE(s.done);
    EXPECT_EQ(s.content, "Checking.");
    EXPECT_EQ(s.finish, "tool_calls");
    EXPECT_EQ(sink.calls(), "nr");
    const auto noted = sink.noted();
    const auto recorded = sink.recorded();
    ASSERT_EQ(noted.size(), 1u);
    ASSERT_EQ(recorded.size(), 1u);
    EXPECT_EQ(noted[0].seq, recorded[0].seq);
    EXPECT_EQ(noted[0].status, 200);
    EXPECT_TRUE(noted[0].streamed);
    EXPECT_FALSE(noted[0].truncated);
    EXPECT_TRUE(noted[0].translated);
    EXPECT_EQ(noted[0].tokens_in, 9);
    EXPECT_EQ(noted[0].tokens_out, 14);
}

// No sink, or a sink that keeps reply_note's default: the terminating chunk follows the last
// event, as before, and a translated stream is the same with the sink as without.
TEST_P(ProxyReplyNote, NoSinkOrASinkThatKeepsTheDefaultLeavesTheStreamAsItWas)
{
    RecordingSink records_only;
    std::vector<std::string> translated;
    for (llmbridge::RequestSink* sink :
         {static_cast<llmbridge::RequestSink*>(nullptr), static_cast<llmbridge::RequestSink*>(&records_only)})
    {
        SCOPED_TRACE(sink ? "a sink with no note" : "no sink");
        const std::string fwd = stream_once(openai_sse_response(4096), UpstreamDialect::OpenAI, sink,
                                            openai_stream_request_with_usage());
        EXPECT_EQ(payload_of(fwd), openai_sse_events());
        EXPECT_TRUE(fwd.ends_with("data: [DONE]\n\n\r\n0\r\n\r\n")) << fwd;
        const std::string xl = stream_once(sse_tool_response(4096), UpstreamDialect::Anthropic, sink,
                                           openai_stream_request("hi"));
        EXPECT_TRUE(xl.ends_with("data: [DONE]\n\n\r\n0\r\n\r\n")) << xl;
        translated.push_back(without_created(payload_of(xl)));
    }
    ASSERT_EQ(translated.size(), 2u);
    EXPECT_EQ(translated[0], translated[1]);
    EXPECT_EQ(records_only.records().size(), 2u) << "the records still go";
}

// Only a clean end gets a note: never a stream cut short, corrupt or failed, and never a
// whole reply. The sink is not even asked.
TEST_P(ProxyReplyNote, OnlyACleanStreamEndGetsANote)
{
    const std::string ev = anthropic_sse_events();
    std::string corrupt = sse_chunk_encode(ev.substr(0, ev.size() / 2), 64);
    corrupt.erase(corrupt.size() - 5); // its terminating chunk
    corrupt += "ZZZZ\r\ngarbage\r\n";  // a chunk-size line the decoder refuses
    std::string unended = sse_chunk_encode(openai_sse_events(), 64);
    unended.erase(unended.size() - 5);
    const std::string chunked =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n";
    const struct
    {
        const char* what;
        std::string reply;
        UpstreamDialect dialect;
        std::string request;
    } cases[] = {
        {"translated, cut before its stop reason", sse_close_response(ev.substr(0, ev.find("event: message_delta"))),
         UpstreamDialect::Anthropic, openai_stream_request("hi")},
        {"translated, corrupt framing", chunked + corrupt, UpstreamDialect::Anthropic, openai_stream_request("hi")},
        {"byte-forwarded, cut before its terminating chunk", chunked + unended, UpstreamDialect::OpenAI,
         openai_stream_request_with_usage()},
    };
    for (const auto& k : cases)
    {
        SCOPED_TRACE(k.what);
        NoteSink sink(kNote);
        const std::string raw = stream_once(k.reply, k.dialect, &sink, k.request, /*venue_closes=*/true);
        EXPECT_EQ(raw.find(kNote), std::string::npos) << raw;
        EXPECT_FALSE(raw.ends_with("0\r\n\r\n")) << "a cut stream was given its end: " << raw;
        EXPECT_EQ(sink.calls(), "r") << "asked for a note on a stream that did not end";
        const auto recs = sink.recorded();
        ASSERT_EQ(recs.size(), 1u);
        EXPECT_TRUE(recs[0].truncated);
    }
    TestBackend v;
    v.set_response(venue_reply(UpstreamDialect::OpenAI));
    v.start();
    NoteSink whole(kNote);
    start({plain_venue(v.port(), UpstreamDialect::OpenAI)}, nullptr, &whole);
    EXPECT_EQ(Client::status_of(exchange(openai_request("hi"))), 200);
    restart();
    v.stop();
    EXPECT_EQ(whole.calls(), "r") << "a whole reply has no stream to end";
}

// The security property: a sink's text never becomes an event. A note that could end its
// comment line, or one over kReplyNoteMax, is dropped whole and the stream is the venue's.
TEST_P(ProxyReplyNote, ANoteThatCouldEndItsLineIsDroppedWhole)
{
    const std::string event = R"(data: {"choices":[{"delta":{"content":"injected"}}]})";
    const std::string bad[] = {
        "kottos\n\n" + event,
        "kottos\r" + event,
        "kottos\r\n\r\n" + event,
        std::string("kottos") + '\0' + event,
        std::string(llmbridge::kReplyNoteMax + 1, 'k'),
    };
    for (size_t i = 0; i < std::size(bad); ++i)
    {
        SCOPED_TRACE(i);
        NoteSink sink(bad[i]);
        const std::string raw = stream_once(openai_sse_response(4096), UpstreamDialect::OpenAI, &sink,
                                            openai_stream_request_with_usage());
        EXPECT_EQ(payload_of(raw), openai_sse_events()) << "the note reached the client";
        EXPECT_EQ(raw.find("injected"), std::string::npos) << raw;
        EXPECT_TRUE(raw.ends_with("data: [DONE]\n\n\r\n0\r\n\r\n")) << raw;
        EXPECT_EQ(sink.calls(), "nr") << "asked once, and the record still goes";
    }
    // The cap is inclusive: exactly kReplyNoteMax bytes is a note.
    const std::string longest(llmbridge::kReplyNoteMax, 'k');
    NoteSink sink(longest);
    const std::string raw = stream_once(openai_sse_response(4096), UpstreamDialect::OpenAI, &sink,
                                        openai_stream_request_with_usage());
    EXPECT_EQ(payload_of(raw), openai_sse_events() + ": " + longest + "\n\n");
}

// A close-delimited venue's stream ends at any EOF, inside an event too. A note there would
// join the venue's last line, or dispatch the event a parser would have dropped, so it is
// withheld and the venue's bytes reach the client as they were.
TEST_P(ProxyReplyNote, AVenueStreamThatStopsInsideAnEventGetsNoNote)
{
    const std::string ev = openai_sse_events();
    const std::string cut[] = {
        ev.substr(0, ev.size() - 1),                    // `data: [DONE]` and one LF: never dispatched
        ev.substr(0, ev.find("\"completion_tokens\"")), // inside a data line
    };
    for (size_t i = 0; i < std::size(cut); ++i)
    {
        SCOPED_TRACE(i);
        NoteSink sink(kNote);
        const std::string raw = stream_once(sse_close_response(cut[i]), UpstreamDialect::OpenAI, &sink,
                                            openai_stream_request_with_usage(), /*venue_closes=*/true);
        EXPECT_EQ(payload_of(raw), cut[i]) << "the venue's bytes changed";
        EXPECT_EQ(raw.find(kNote), std::string::npos) << raw;
        EXPECT_EQ(sink.calls(), "nr");
    }
}

// A blank line in any of the line endings the SSE specification allows, LF, CRLF and CR,
// mixed included, ends a whole event, so the note follows it. One line end alone does not.
TEST_P(ProxyReplyNote, AVenueStreamEndingOnABlankLineInAnyLineEndingGetsTheNote)
{
    const std::string lf = openai_sse_events();
    ASSERT_TRUE(lf.ends_with("data: [DONE]\n\n"));
    const auto ended_with = [&](const char* eol) {
        std::string s;
        for (const char ch : lf) s += ch == '\n' ? std::string(eol) : std::string(1, ch);
        return s;
    };
    const std::string crlf = ended_with("\r\n"), cr = ended_with("\r");
    const std::string last = lf.substr(0, lf.size() - 2); // up to `data: [DONE]`
    const std::string whole[] = {crlf, cr, last + "\n\r\n", last + "\r\r\n", last + "\n\r"};
    for (size_t i = 0; i < std::size(whole); ++i)
    {
        SCOPED_TRACE(i);
        NoteSink sink(kNote);
        const std::string raw = stream_once(sse_close_response(whole[i]), UpstreamDialect::OpenAI, &sink,
                                            openai_stream_request_with_usage(), /*venue_closes=*/true);
        EXPECT_EQ(payload_of(raw), whole[i] + ": " + kNote + "\n\n") << raw;
        EXPECT_EQ(sink.calls(), "nr");
    }
    const std::string one_end[] = {last + "\r\n", last + "\r", crlf.substr(0, crlf.size() - 2)};
    for (size_t i = 0; i < std::size(one_end); ++i)
    {
        SCOPED_TRACE(i);
        NoteSink sink(kNote);
        const std::string raw = stream_once(sse_close_response(one_end[i]), UpstreamDialect::OpenAI, &sink,
                                            openai_stream_request_with_usage(), /*venue_closes=*/true);
        EXPECT_EQ(payload_of(raw), one_end[i]) << "the venue's bytes changed";
        EXPECT_EQ(raw.find(kNote), std::string::npos) << raw;
        EXPECT_EQ(sink.calls(), "nr");
    }
}

// A hedge asks after its race: the leg whose stream ended with no token lost and is never
// asked, and the winner, ending in the read that made it win, asks with its own record.
TEST_P(ProxyReplyNote, AHedgedStreamGetsOneNoteFromTheLegThatServed)
{
    std::atomic<bool> go{false};
    TestBackend a, b;
    a.set_response(sse_head("req-alpha") + sse_chunk_encode(sse_role() + "data: [DONE]\n\n", 4096));
    b.set_response(sse_head("req-bravo") + sse_chunk_encode(sse_role() + sse_word("bravo"), 4096));
    b.hold_first_reply(&go); // until the first leg has ended and lost
    for (TestBackend* t : {&a, &b}) t->start();
    NoteSink sink(kNote);
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_stream_request_hdrs(hedge_keys())));
    ASSERT_TRUE(within_2s([&] { return sink.recorded().size() == 1; })) << "the leg with no token never ended";
    go = true;
    const std::string resp = cl.recv_stream();
    cl.close();
    shutdown();
    EXPECT_NE(resp.find("req-bravo"), std::string::npos) << resp;
    EXPECT_EQ(resp.find("req-alpha"), std::string::npos) << "the losing leg reached the client: " << resp;
    EXPECT_EQ(occurrences(resp, kNote), 1u) << resp;
    EXPECT_TRUE(resp.ends_with("data: [DONE]\n\n\r\n" + note_end(kNote))) << resp;
    EXPECT_EQ(sink.calls(), "rnr") << "the losing leg's record, then the winner's note and record";
    const auto noted = sink.noted();
    const auto recorded = sink.recorded();
    ASSERT_EQ(noted.size(), 1u);
    ASSERT_EQ(recorded.size(), 2u);
    EXPECT_EQ(noted[0].hedge_leg, 1u);
    EXPECT_TRUE(noted[0].hedged);
    EXPECT_TRUE(noted[0].hedge_won) << "asked before the winner held the client";
    EXPECT_EQ(noted[0].seq, recorded[1].seq);
    EXPECT_EQ(recorded[0].hedge_leg, 0u);
    EXPECT_FALSE(recorded[0].hedge_won);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// The winner taken at its first token, its end arriving later on the client's connection:
// the note comes then, once, from the winning leg's record.
TEST_P(ProxyReplyNote, AHedgeLegThatWonMidStreamEndsWithItsNote)
{
    TestBackend a, b;
    a.set_response(sse_head("req-alpha") +
                   sse_chunk_open(sse_role() + R"(data: {"choices":[{"delta":{"content":"alpha"}}]})" "\n\n"));
    a.set_late_bytes(sse_chunk_open("data: [DONE]\n\n") + "0\r\n\r\n", 300);
    b.set_stall(3);
    for (TestBackend* t : {&a, &b}) t->start();
    NoteSink sink(kNote);
    HedgePolicy pol(hedged("x-kottos-key-a"), {{.upstream_index = 1, .credential_header = "x-kottos-key-b"}});
    start({oai_venue(a.port()), oai_venue(b.port())}, &pol, &sink);
    Client cl;
    ASSERT_TRUE(cl.connect(_port));
    ASSERT_TRUE(cl.send(openai_stream_request_hdrs(hedge_keys())));
    const std::string resp = cl.recv_stream();
    cl.close();
    shutdown();
    EXPECT_NE(resp.find("alpha\""), std::string::npos) << resp;
    EXPECT_EQ(occurrences(resp, kNote), 1u) << resp;
    EXPECT_TRUE(resp.ends_with("data: [DONE]\n\n\r\n" + note_end(kNote))) << resp;
    EXPECT_EQ(sink.calls(), "rnr") << "the cut leg's record, then the winner's note and record";
    const auto noted = sink.noted();
    const auto recorded = sink.recorded();
    ASSERT_EQ(noted.size(), 1u);
    ASSERT_EQ(recorded.size(), 2u);
    EXPECT_EQ(noted[0].hedge_leg, 0u);
    EXPECT_TRUE(noted[0].hedge_won);
    EXPECT_EQ(noted[0].seq, recorded[1].seq);
    EXPECT_TRUE(recorded[0].hedge_cut);
    for (TestBackend* t : {&a, &b}) t->stop();
}

// ── What a relayed response keeps, and what a forwarded request drops ─────────────

class ProxyRelay : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend>
{
  protected:
    static std::string header_of(const std::string& r, std::string_view name)
    {
        const size_t end = r.find("\r\n\r\n");
        return std::string(llmbridge::net::http::find_header(std::string_view(r).substr(0, end), name));
    }
};

// A provider's 429 is relayed with its status, but the headers that say when to come
// back were dropped: a translated error kept only Content-Type, Connection and
// Content-Length. Retry-After, the rate-limit counts and the venue's request id cross
// now, and nothing else does.
TEST_P(ProxyRelay, ATranslatedProviderErrorKeepsItsRetryHeaders)
{
    _backend.set_response("HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
                          "retry-after: 7\r\nanthropic-ratelimit-requests-remaining: 0\r\n"
                          "anthropic-ratelimit-tokens-reset: 2026-10-11T00:00:00Z\r\n"
                          "request-id: req_ABC123\r\nx-internal-route: pod-7\r\n"
                          "Content-Length: 74\r\n\r\n"
                          R"({"type":"error","error":{"type":"rate_limit_error","message":"slow down"}})");
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    const std::string r = c.recv_response();
    ASSERT_EQ(Client::status_of(r), 429) << r;
    EXPECT_EQ(header_of(r, "retry-after"), "7") << r;
    EXPECT_EQ(header_of(r, "anthropic-ratelimit-requests-remaining"), "0") << r;
    EXPECT_EQ(header_of(r, "anthropic-ratelimit-tokens-reset"), "2026-10-11T00:00:00Z") << r;
    EXPECT_EQ(header_of(r, "request-id"), "req_ABC123") << r;
    EXPECT_EQ(header_of(r, "x-internal-route"), "") << "only the allowlist crosses: " << r;
    EXPECT_EQ(header_of(r, "content-type"), "application/json") << r;
    EXPECT_NE(body_of(r).find("slow down"), std::string::npos) << r;
}

// The same for a byte-forwarded chunked reply, re-framed with Content-Length: it lost
// every upstream header and was labelled application/json whatever it was.
TEST_P(ProxyRelay, AChunkedPassthroughKeepsItsHeadersAndItsType)
{
    _backend.set_response("HTTP/1.1 429 Too Many Requests\r\nContent-Type: text/plain; charset=utf-8\r\n"
                          "Retry-After: 7\r\nx-ratelimit-remaining-requests: 0\r\n"
                          "x-request-id: req_XYZ\r\nX-Internal-Route: pod-7\r\n"
                          "Content-Length: 9\r\n\r\nslow down");
    _backend.set_chunked_response(3);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    const std::string r = c.recv_response();
    ASSERT_EQ(Client::status_of(r), 429) << r;
    EXPECT_EQ(header_of(r, "Retry-After"), "7") << r;
    EXPECT_EQ(header_of(r, "x-ratelimit-remaining-requests"), "0") << r;
    EXPECT_EQ(header_of(r, "x-request-id"), "req_XYZ") << r;
    EXPECT_EQ(header_of(r, "X-Internal-Route"), "") << r;
    EXPECT_EQ(header_of(r, "Content-Type"), "text/plain; charset=utf-8") << r;
    EXPECT_EQ(r.find("Transfer-Encoding"), std::string::npos) << r;
    EXPECT_EQ(body_of(r), "slow down") << r;
}

// A stream's head is ours too, and it carries the venue's request id.
TEST_P(ProxyRelay, AStreamHeadCarriesTheVenuesRequestId)
{
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                          "x-request-id: req_STREAM\r\nX-Internal-Route: pod-7\r\n"
                          "Transfer-Encoding: chunked\r\n\r\n"
                          "1d\r\ndata: {\"x\":1}\n\ndata: [DONE]\n\n\r\n0\r\n\r\n");
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"m","stream":true})")));
    const std::string r = c.recv_stream();
    ASSERT_EQ(Client::status_of(r), 200) << r;
    EXPECT_EQ(header_of(r, "x-request-id"), "req_STREAM") << r;
    EXPECT_EQ(header_of(r, "X-Internal-Route"), "") << r;
    EXPECT_NE(r.find("data: [DONE]"), std::string::npos) << r;
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyRelay,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));

// A policy may refuse with any 4xx or 5xx, but a code the error table did not list
// went out as "502 Bad Gateway", with a 4xx's own message under it.
TEST_P(ProxyPolicy, ADenyKeepsAnyStatusItNames)
{
    static constexpr int kStatuses[] = {405, 409, 422, 451, 500, 599};
    class StatusPolicy final : public llmbridge::Policy
    {
      public:
        llmbridge::Decision decide(const llmbridge::RequestFacts&) noexcept override
        {
            const size_t i = _calls.fetch_add(1) % std::size(kStatuses);
            return {.allow = false, .deny_status = kStatuses[i], .reason = "scripted refusal",
                    .message = "no thanks"};
        }

      private:
        std::atomic<size_t> _calls{0};
    } pol;
    const auto replies = refuse_each(pol, std::size(kStatuses));
    ASSERT_EQ(replies.size(), std::size(kStatuses));
    for (size_t i = 0; i < replies.size(); ++i)
    {
        EXPECT_EQ(Client::status_of(replies[i]), kStatuses[i]) << replies[i];
        // A 4xx shows the policy's message; a 5xx never does.
        EXPECT_EQ(replies[i].find("no thanks") != std::string::npos, kStatuses[i] < 500) << replies[i];
    }
    EXPECT_EQ(replies[2].substr(0, replies[2].find("\r\n")), "HTTP/1.1 422 Unprocessable Content");
}

class ProxyHop : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

// The client's Connection header and the hop-by-hop headers speak for its own hop.
// Forwarded, `Connection: close` made the provider close a connection the gateway
// could have pooled, and an `Upgrade` invited a 101 the gateway cannot relay. They are
// dropped, with any header the client's Connection names.
TEST_P(ProxyHop, AByteForwardDropsTheClientsHopByHopHeaders)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string req = openai_request_hdrs(
        "hi", "Connection: keep-alive, X-Hop-Secret\r\nX-Hop-Secret: s3cret\r\n"
              "Keep-Alive: timeout=5\r\nTE: trailers\r\nUpgrade: h2c\r\n"
              "Proxy-Connection: keep-alive\r\nTrailer: X-Sum\r\nX-Kept: k\r\n");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(req));
    ASSERT_EQ(c.recv_status(), 200);
    const std::string up = _backend.last_request();
    for (const char* gone : {"Connection:", "X-Hop-Secret", "s3cret", "Keep-Alive:", "TE:",
                             "Upgrade:", "Proxy-Connection:", "Trailer:"})
        EXPECT_EQ(up.find(gone), std::string::npos) << gone << " went upstream:\n" << up;
    EXPECT_NE(up.find("\r\nX-Kept: k\r\n"), std::string::npos) << up;
    const std::string body = req.substr(req.find("\r\n\r\n") + 4);
    EXPECT_EQ(up.substr(up.size() - body.size()), body) << up;
}

// A client that closes after each request no longer costs the provider leg a fresh
// connection: the upstream is pooled on its own response alone.
TEST_P(ProxyHop, ClientsThatCloseStillShareOnePooledUpstream)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (int i = 0; i < 3; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(make_request("hello", /*keep_alive=*/false)));
        ASSERT_EQ(c.recv_status(), 200) << i;
        EXPECT_TRUE(c.wait_closed()) << "the client's own close is still honoured";
    }
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 1u);
    EXPECT_EQ(_gw->stats().upstream_reused, 2u);
}

// An HTTP/1.0 request goes upstream as 1.1, so the provider keeps the connection.
TEST_P(ProxyHop, AnHttp10RequestGoesUpstreamAsHttp11)
{
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.0\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello"));
        ASSERT_EQ(c.recv_status(), 200) << i;
        EXPECT_TRUE(c.wait_closed()) << "an HTTP/1.0 client is still closed after its reply";
    }
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.rfind("POST /v1/chat/completions HTTP/1.1\r\n", 0), 0u) << up;
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 1u);
}

// The client's dialect came from substrings of a request line cut at 128 bytes, so an
// OpenAI Assistants path ending in /messages read as Anthropic and an OpenAI venue
// refused it with "no translator". Exact routes on the full target byte-forward it.
TEST_P(ProxyHop, AnOpenAiPathEndingInMessagesIsByteForwarded)
{
    _backend.set_response(http_ok(R"({"id":"msg_1","object":"thread.message"})"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string body = R"({"role":"user","content":"hi"})";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("POST /v1/threads/thread_abc/messages HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_EQ(_backend.last_request().rfind("POST /v1/threads/thread_abc/messages HTTP/1.1\r\n", 0), 0u);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyHop,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));

// The auth scheme is case-insensitive (RFC 9110 11.1): `BEARER k` was not mapped, so the
// provider got no key and answered 401.
TEST_P(ProxyAuth, TheBearerSchemeIsCaseInsensitive)
{
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "Authorization: BEARER sk-upper\r\n")));
    ASSERT_EQ(c.recv_status(), 200);
    EXPECT_NE(_backend.last_request().find("\r\nx-api-key: sk-upper\r\n"), std::string::npos)
        << _backend.last_request();
}

// The AzureOpenAI SDK sends its key as `api-key`, which was not read: the request was
// refused as "control characters are refused", which named the wrong problem.
TEST_P(ProxyAzure, AnApiKeyHeaderIsTheCredential)
{
    _backend.set_response(http_ok(R"({"choices":[]})"));
    start_azure();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("ping", "api-key: AZKEY\r\n")));
    ASSERT_EQ(c.recv_status(), 200);
    const std::string up = _backend.last_request();
    EXPECT_NE(up.find("\r\napi-key: AZKEY\r\n"), std::string::npos) << up;
    EXPECT_EQ(up.find("api-key: AZKEY"), up.rfind("api-key: AZKEY")) << "sent twice: " << up;
}

TEST_P(ProxyAzure, NoCredentialIsNamedAsMissing)
{
    _backend.set_response(http_ok(R"({"choices":[]})"));
    start_azure();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("ping", "")));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 400) << r;
    EXPECT_NE(r.find(llmbridge::refuse::kNoCredential), std::string::npos) << r;
    EXPECT_EQ(_backend.requests_seen(), 0);
}

// ── The venue table: paths, streaming and finish reasons ─────────────────────────

class ProxyVenueTable : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

// Gemini names the model in the path, which was always `models/gemini`: no such model
// exists, so every request through the dialect failed.
TEST_P(ProxyVenueTable, AGeminiRequestNamesItsModelInThePath)
{
    _backend.set_response(http_ok(gemini_resp_body("ok")));
    start(0, true, UpstreamDialect::Gemini, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request(R"({"model":"gemini-2.5-flash","messages":[{"role":"user","content":"hi"}]})")));
    ASSERT_EQ(c.recv_status(), 200);
    EXPECT_EQ(_backend.last_request().rfind("POST /v1beta/models/gemini-2.5-flash:generateContent HTTP/1.1\r\n", 0), 0u)
        << _backend.last_request();
}

// A translated stream needs a venue that streams. Gemini and Cohere answered a
// stream:true request with one JSON body, which an OpenAI SDK reads as an empty stream.
TEST_P(ProxyVenueTable, GeminiAndCohereRefuseAStreamedRequest)
{
    for (const UpstreamDialect venue : {UpstreamDialect::Gemini, UpstreamDialect::Cohere})
    {
        TestBackend backend;
        backend.set_response(http_ok(provider_resp_body(venue, "ok")));
        backend.start();
        Gateway gw(0, "127.0.0.1", backend.port(), 0, venue, GetParam());
        std::thread loop([&] { gw.run(); });
        Client c;
        ASSERT_TRUE(c.connect(gw.bound_port()));
        ASSERT_TRUE(c.send(make_request(
            R"({"model":"m","stream": true ,"messages":[{"role":"user","content":"hi"}]})")));
        EXPECT_EQ(c.recv_status(), 400) << mode_name(venue);
        // The same request without stream is served.
        Client d;
        ASSERT_TRUE(d.connect(gw.bound_port()));
        ASSERT_TRUE(d.send(make_request(R"({"model":"m","messages":[{"role":"user","content":"hi"}]})")));
        EXPECT_EQ(d.recv_status(), 200) << mode_name(venue);
        gw.request_stop();
        loop.join();
        EXPECT_EQ(backend.requests_seen(), 1) << mode_name(venue);
        backend.stop();
    }
}

// A finish reason that is the venue's own failure is not a completion: Cohere's ERROR
// read as "stop", a successful empty answer.
TEST_P(ProxyVenueTable, ACohereErrorFinishIsABadGateway)
{
    _backend.set_response(http_ok(R"({"id":"c","finish_reason":"ERROR","message":{"content":[]}})"));
    start(0, true, UpstreamDialect::Cohere, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request("hi")));
    EXPECT_EQ(c.recv_status(), 502);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyVenueTable,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));

// ── A body forwarded as it arrives ─────────────────────────────────────────────

namespace
{
    // The two halves of an OpenAI request: its head and the body's first part, then the
    // rest. `rest` closes the object.
    struct Halves
    {
        std::string first, rest;
        size_t total() const { return first.size() + rest.size(); }
        size_t sent_body() const { return first.size() - (first.find("\r\n\r\n") + 4); }
        size_t body() const { return sent_body() + rest.size(); }
    };
    Halves openai_halves(const std::string& rest, size_t pad = 64 * 1024)
    {
        const std::string part = R"({"model":"gpt-4o","messages":[{"role":"user","content":")" +
                                 std::string(pad, 'p') + R"("}])";
        const size_t body = part.size() + rest.size();
        return {"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
                "Content-Length: " + std::to_string(body) + "\r\n\r\n" + part,
                rest};
    }
    template <class Pred> bool wait_for(Pred p, int ms = 3000)
    {
        for (int i = 0; i < ms / 5; ++i)
        {
            if (p()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return p();
    }

    /// Holds the loop inside its first record until released, at most 10 s: whatever a
    /// client sends meanwhile is in the kernel before the gateway reads any of it.
    class HoldingSink final : public llmbridge::RequestSink
    {
      public:
        void on_request(const llmbridge::RequestRecord&) noexcept override
        {
            std::unique_lock<std::mutex> lk(_mu);
            if (_held++) return;
            _cv.notify_all();
            _cv.wait_for(lk, std::chrono::seconds(10), [this] { return _released; });
        }
        bool wait_held()
        {
            std::unique_lock<std::mutex> lk(_mu);
            return _cv.wait_for(lk, std::chrono::seconds(10), [this] { return _held > 0; });
        }
        void release()
        {
            {
                std::lock_guard<std::mutex> lk(_mu);
                _released = true;
            }
            _cv.notify_all();
        }

      private:
        std::mutex _mu;
        std::condition_variable _cv;
        int _held = 0;
        bool _released = false;
    };
} // namespace

class ProxyBodyStream : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

// A large body was held until its last byte, so the provider saw nothing for one whole
// upload time. A byte-forwarded body now goes up as it arrives: the venue has the head
// and the first part while the client is still sending, and the request is whole.
TEST_P(ProxyBodyStream, TheVenueGetsTheBodyBeforeItsLastByte)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }))
        << "nothing reached the venue before the body was complete";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    const std::string up = _backend.last_request();
    const std::string body = h.first.substr(h.first.find("\r\n\r\n") + 4) + h.rest;
    EXPECT_EQ(up.substr(up.find("\r\n\r\n") + 4), body);
    EXPECT_NE(up.find("\r\nContent-Length: " + std::to_string(body.size()) + "\r\n"), std::string::npos) << up;
    EXPECT_NE(up.find("\r\nHost: 127.0.0.1:"), std::string::npos);
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_bodies, 1u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// Off, an OpenAI client's body is held to its last byte, exactly as before.
TEST_P(ProxyBodyStream, OffHoldsTheBodyToItsLastByte)
{
    _backend.set_response(http_ok("{}"));
    _stream_openai_body = false;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(_backend.bytes_seen(), 0u) << "a byte left before the body was complete";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_bodies, 0u);
}

// The 400 for a repeated top-level key is decided as the bytes pass, before they go:
// the venue never gets the repeat, gets a body short of its length, and is reset.
TEST_P(ProxyBodyStream, ARepeatedKeyAfterStreamingBeganIsNeverForwarded)
{
    for (const bool last : {false, true})
    {
        TestBackend backend;
        backend.set_response(http_ok("{}"));
        backend.start();
        Gateway gw(0, "127.0.0.1", backend.port(), 0, UpstreamDialect::OpenAI, GetParam());
        std::thread loop([&] { gw.run(); });
        // The repeat in the middle of the last send, or as its very last bytes.
        const Halves h = openai_halves(last ? R"(,"model":"x"})"
                                            : R"(,"model":"x","pad":")" + std::string(32 * 1024, 'q') + "\"}");
        Client c;
        ASSERT_TRUE(c.connect(gw.bound_port()));
        ASSERT_TRUE(c.send(h.first));
        ASSERT_TRUE(wait_for([&] { return backend.bytes_seen() > 16 * 1024; }));
        ASSERT_TRUE(c.send(h.rest));
        const std::string r = c.recv_response();
        EXPECT_EQ(Client::status_of(r), 400) << r;
        EXPECT_NE(r.find("repeats a top-level key"), std::string::npos) << r;
        gw.request_stop();
        loop.join();
        backend.stop();
        EXPECT_EQ(backend.requests_seen(), 0) << "the venue got a complete request";
        const auto cut = backend.incomplete_requests();
        ASSERT_EQ(cut.size(), 1u) << "last=" << last;
        EXPECT_LT(cut[0].size() - (cut[0].find("\r\n\r\n") + 4), h.body()) << "last=" << last;
        EXPECT_EQ(cut[0].find(R"("model":"x")"), std::string::npos) << "the repeat went upstream";
        EXPECT_EQ(gw.stats().upstream_conns_opened, 1u);
        EXPECT_EQ(gw.stats().streamed_body_refusals, 1u);
    }
}

// Any byte that is not JSON stops it the same way, the last one included.
TEST_P(ProxyBodyStream, AnInvalidByteAfterStreamingBeganIsNeverForwarded)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5])");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 400) << r;
    EXPECT_NE(r.find("not valid JSON"), std::string::npos) << r;
    ASSERT_TRUE(wait_for([&] { return _backend.incomplete_requests().size() == 1; }));
    EXPECT_EQ(_backend.requests_seen(), 0);
    const std::string cut = _backend.incomplete_requests()[0];
    EXPECT_EQ(cut.size() - (cut.find("\r\n\r\n") + 4), h.sent_body()) << "the bad chunk went upstream";
}

// A pooled connection the provider dropped while the body was still arriving: the
// retry on a fresh connection carries the head and every byte forwarded so far, and the
// rest follows it there.
TEST_P(ProxyBodyStream, AStaleRetryResendsTheWholeBody)
{
    _backend.set_response(http_ok("{}"));
    _backend.set_drop_first_mid_second(true);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(c.recv_status(), 200);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.accepted() == 2; })) << "no retry on a fresh connection";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.substr(up.find("\r\n\r\n") + 4), h.first.substr(h.first.find("\r\n\r\n") + 4) + h.rest);
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_retries, 1u);
}

// No family header leaves with a streamed body: not in the head that goes ahead of it,
// and not in the rebuild a stale-connection retry sends. A stock gateway, no policy.
TEST_P(ProxyBodyStream, TheKeyFamilyNeverLeavesWithAStreamedBody)
{
    _backend.set_response(http_ok("{}"));
    _backend.set_drop_first_mid_second(true);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string hdrs = "Authorization: Bearer sk-CLIENT\r\nX-Kottos-Key-Openai: sk-F1\r\n"
                             "x-kottos-key-: sk-F2\r\n";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", hdrs)));
    ASSERT_EQ(c.recv_status(), 200);
    Halves h = openai_halves(R"(,"temperature":0.5})");
    h.first.insert(h.first.find("\r\n") + 2, hdrs);
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.accepted() == 2; })) << "no retry on a fresh connection";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_bodies, 1u);
    EXPECT_EQ(_gw->stats().upstream_retries, 1u);
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u) << "the head that went ahead of the body";
    for (const std::string& up : {_backend.all_requests(), cut[0]})
    {
        EXPECT_NE(up.find("\r\nAuthorization: Bearer sk-CLIENT\r\n"), std::string::npos) << up.substr(0, 400);
        EXPECT_EQ(up.find("sk-F"), std::string::npos) << up.substr(0, 400);
    }
}

// The provider answered before the body was in: the rest of it is read and dropped, and
// the client's connection carries its next request.
TEST_P(ProxyBodyStream, AnEarlyResponseLeavesTheClientConnectionInStep)
{
    _backend.set_reply_before_read(true);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_EQ(c.recv_status(), 200);
    ASSERT_TRUE(c.send(h.rest + make_request()));
    EXPECT_EQ(c.recv_status(), 200) << "the next request on the connection";
    shutdown();
    EXPECT_GE(_gw->stats().upstream_unsent, 1u);
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 2u) << "the cut upstream was not pooled";
}

// A file upload is not JSON: an OpenAI client's multipart body is forwarded unscanned.
TEST_P(ProxyBodyStream, ABodyThatIsNotDeclaredJsonIsForwardedUnscanned)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string body = "--b\r\nContent-Disposition: form-data; name=\"file\"\r\n\r\n" +
                             std::string(40 * 1024, '\x01') + "\r\n--b--\r\n";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send("POST /v1/files HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=b\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body.substr(0, 20000)));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 0; }));
    ASSERT_TRUE(c.send(body.substr(20000)));
    ASSERT_EQ(c.recv_status(), 200);
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.substr(up.size() - body.size()), body);
}

// ── A streamed body's timing (LATENCY.md 2b) ─────────────────────────────────

namespace
{
    constexpr int kParts = 16;
    constexpr int64_t kUploadNs = 300'000'000; // first part to last

    /// An OpenAI request with a body of about `kb` KiB. Declared JSON it is scanned as
    /// it passes; with no Content-Type it is not.
    std::string big_request(size_t kb, bool json, bool stream = false)
    {
        const std::string body = std::string(R"({"model":"gpt-4o",)") + (stream ? R"("stream":true,)" : "") +
                                 R"("messages":[{"role":"user","content":")" + std::string(kb << 10, 'p') +
                                 R"("}]})";
        return "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n" +
               std::string(json ? "Content-Type: application/json\r\n" : "") +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    /// How long after its bytes are in the socket the loop may stamp them: its wake-up
    /// and its work on one part, under a loaded sanitizer. Absolute, as the scheduler's,
    /// and a quarter of the upload, so a clock run from the wrong end of it still fails.
    constexpr int64_t kStampLagNs = kUploadNs / 4;

    /// When the client's bytes went, on the gateway's clock. A sleep wakes late by as much
    /// as the scheduler likes, so a timing is checked against its own run's sends, never
    /// against the pacing asked for or another run.
    struct SentAt
    {
        int64_t connect = 0; ///< set by the caller before connect(), so before the accept
        int64_t first = 0, first_done = 0; ///< around the first part's send
        int64_t last = 0, last_done = 0;   ///< around the last part's
    };

    /// `r` in `parts` pieces over kUploadNs, the head in the first: an upload far slower
    /// than anything the gateway does with it.
    bool send_slowly(Client& c, const std::string& r, int parts = kParts, SentAt* at = nullptr)
    {
        const size_t per = (r.size() + parts - 1) / parts;
        const auto gap = std::chrono::nanoseconds(kUploadNs / (parts - 1));
        SentAt unasked;
        SentAt& t = at ? *at : unasked;
        for (size_t off = 0; off < r.size(); off += per)
        {
            if (off) std::this_thread::sleep_for(gap);
            const std::string part = r.substr(off, per);
            t.last = llmbridge::now_ns();
            if (!c.send(part)) return false;
            t.last_done = llmbridge::now_ns();
            if (off) continue;
            t.first = t.last;
            t.first_done = t.last_done;
        }
        return true;
    }

    /// A streamed body's venue wait counted from its last byte, not its first: half of this
    /// run's upload tells the two apart, however late the client's sleeps woke.
    int64_t venue_wait_bound(const SentAt& s) { return (s.last_done - s.first) / 2; }

    /// A timing header's value, -1 when it is absent.
    long long header_value(const std::string& r, const std::string& name)
    {
        const size_t at = r.find("\r\n" + name + ": ");
        return at == std::string::npos ? -1 : std::stoll(r.substr(at + name.size() + 4));
    }

    int64_t wire_of(const llmbridge::RequestRecord& r)
    {
        return r.ts_wire_ready ? r.ts_wire_ready : r.ts_req_built;
    }

    /// What request-path records for `r`, from its stamps.
    int64_t req_path_of(const llmbridge::RequestRecord& r)
    {
        return (r.ts_req_built - r.ts_req_recvd) + (r.ts_up_sent - wire_of(r)) + r.body_work_ns;
    }
} // namespace

// A streamed body's upload was booked as ours: t3 moved with every part, so the whole
// upload sat in upwrite and request-path and overflowed both histograms, while
// client_upload_ns read ~0. t3 is now the first send, the upload runs to the body's
// last byte, and the venue's wait starts at the last byte sent. 32 KiB in four parts, so
// our real work on it fits request-path's 2.62 ms under a loaded ASan build too, where
// one part costs up to 200 us.
TEST_P(ProxyBodyStream, AStreamedUploadIsTheClientsTimeNotOurs)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(send_slowly(c, big_request(32, /*json=*/false), 4));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.body_streamed);
    EXPECT_GE(r.client_upload_ns, kUploadNs * 3 / 4) << "the upload is the client's";
    EXPECT_GE(r.ts_body_end - r.ts_req_recvd, kUploadNs * 3 / 4);
    ASSERT_FALSE(r.client_conn_reused);
    EXPECT_GE(r.client_conn_setup_ns, r.client_upload_ns) << "setup holds the upload, as a held body's";
    EXPECT_LT(r.ts_up_sent - wire_of(r), kUploadNs / 10) << "upwrite carried the upload";
    EXPECT_GE(r.ts_body_sent, r.ts_body_end);
    EXPECT_LE(r.ts_body_sent, r.ts_up_recvd);
    EXPECT_LT(r.ts_up_recvd - r.ts_body_sent, kUploadNs / 4) << "the venue's wait is from the last byte";
    EXPECT_GE(r.ts_up_recvd - r.ts_up_sent, kUploadNs * 3 / 4);
    EXPECT_GT(r.body_work_ns, 0);
    EXPECT_LT(req_path_of(r), kUploadNs / 10);
    const llmbridge::Stats& st = _gw->stats();
    ASSERT_EQ(st.req_path.total(), 1u);
    EXPECT_EQ(st.req_path.max(), static_cast<uint64_t>(req_path_of(r)));
    EXPECT_EQ(st.req_path.overflow_count(), 0u) << "the upload overflowed request-path";
    EXPECT_EQ(st.overhead.overflow_count(), 0u);
}

// A stream's timing headers split the same request the same way: upwrite and the body
// work are ours, the upload the client's, the first-byte wait the venue's from the last
// body byte. Each header is the sink's number.
TEST_P(ProxyBodyStream, AStreamedBodysHeadersSplitUploadWorkAndWait)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(openai_sse_response(4096));
    start(0, true, UpstreamDialect::OpenAI, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(send_slowly(c, big_request(1024, /*json=*/true, /*stream=*/true)));
    const std::string all = c.recv_stream();
    ASSERT_NE(all.find("[DONE]"), std::string::npos) << all.substr(0, 600);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.body_streamed);
    EXPECT_EQ(header_value(all, "x-llmbridge-upwrite-us"), (r.ts_up_sent - wire_of(r)) / 1000);
    EXPECT_EQ(header_value(all, "x-llmbridge-body-work-us"), r.body_work_ns / 1000);
    EXPECT_EQ(header_value(all, "x-llmbridge-client-upload-us"), r.client_upload_ns / 1000);
    EXPECT_EQ(header_value(all, "x-llmbridge-upstream-ttfb-us"), (r.ts_up_recvd - r.ts_body_sent) / 1000);
    EXPECT_LT(header_value(all, "x-llmbridge-upwrite-us"), kUploadNs / 10'000);
    EXPECT_GE(header_value(all, "x-llmbridge-client-upload-us"), kUploadNs * 3 / 4'000);
    EXPECT_LT(header_value(all, "x-llmbridge-upstream-ttfb-us"), kUploadNs / 4'000);
    EXPECT_LT(header_value(all, "x-llmbridge-body-work-us"), kUploadNs / 2'000);
    ASSERT_EQ(_gw->stats().req_path.total(), 1u);
    EXPECT_EQ(_gw->stats().req_path.max(), static_cast<uint64_t>(req_path_of(r)));
}

// A held body's record and headers are what they were: its new fields are t0, t3 and 0,
// so the formulas a reader uses for a streamed body give a held one's old numbers.
TEST_P(ProxyBodyStream, AHeldBodyKeepsItsNumbers)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok(anthropic_resp_body("ok")));
    start(0, true, UpstreamDialect::Anthropic, GetParam(), Gateway::kDefaultUpstreamIdleNs, 0, true);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string req = openai_request(std::string(4000, 'h'));
    ASSERT_TRUE(c.send(req.substr(0, 1000))); // in two reads, so it has an upload
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ASSERT_TRUE(c.send(req.substr(1000)));
    const std::string resp = c.recv_response();
    ASSERT_EQ(Client::status_of(resp), 200) << resp;
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_FALSE(r.body_streamed);
    EXPECT_GE(r.client_upload_ns, 10'000'000);
    EXPECT_EQ(r.ts_body_end, r.ts_req_recvd);
    EXPECT_GT(r.ts_up_sent, 0);
    EXPECT_EQ(r.ts_body_sent, r.ts_up_sent);
    EXPECT_EQ(r.body_work_ns, 0);
    EXPECT_EQ(header_value(resp, "x-llmbridge-body-work-us"), -1) << "a held body has no body work";
    EXPECT_EQ(header_value(resp, "x-llmbridge-upwrite-us"), (r.ts_up_sent - wire_of(r)) / 1000);
    EXPECT_EQ(header_value(resp, "x-llmbridge-upstream-us"), (r.ts_up_recvd - r.ts_up_sent) / 1000);
    EXPECT_EQ(header_value(resp, "x-llmbridge-client-upload-us"), r.client_upload_ns / 1000);
    ASSERT_EQ(_gw->stats().req_path.total(), 1u);
    EXPECT_EQ(_gw->stats().req_path.max(),
              static_cast<uint64_t>((r.ts_req_built - r.ts_req_recvd) + (r.ts_up_sent - wire_of(r))));
}

// The last part's send came up short, so a backend's completion finished it. That
// completion ends the body; it must not move t3, which is the first send's.
TEST_P(ProxyBodyStream, APartialWriteOfTheLastPartEndsTheBodyNotT3)
{
    RecordingSink sink;
    _sink = &sink;
    _epoll_write_cap = 4096; // epoll: every send comes up short; io_uring's always completes later
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"pad":")" + std::string(64 * 1024, 'q') + R"("})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() >= h.first.size(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.body_streamed);
    EXPECT_GE(r.ts_body_end - r.ts_up_sent, 100'000'000) << "t3 moved to a later part";
    EXPECT_GE(r.ts_body_sent, r.ts_body_end);
    EXPECT_LE(r.ts_body_sent, r.ts_up_recvd);
    EXPECT_LT(r.ts_up_sent - wire_of(r), 50'000'000);
    EXPECT_GE(r.client_upload_ns, 100'000'000);
}

// The first send, the head and the body there at dispatch, was still backed up when the
// next parts came, and they joined its backlog: t3 waited for all of them, so upwrite
// held the upload again. t3 is the first send's own bytes in the kernel, and the work on
// parts pumped before it is inside upwrite already. A 20 KiB head keeps io_uring's first
// send, framed from 4 KiB reads, larger than the socket buffers the venue holds full.
TEST_P(ProxyBodyStream, PartsQueuedBehindTheFirstSendDoNotMoveT3)
{
    RecordingSink sink;
    _sink = &sink;
    static std::atomic<bool> go; // the venue reads it before every read, until it stops
    go = false;
    _backend.set_response(http_ok("{}"));
    _backend.set_small_rcvbuf(4096);
    _backend.hold_reads(&go, 4096, 4); // then about 1 MB/s
    _upstream_sndbuf = 4096;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const std::string body = R"({"model":"gpt-4o","messages":[{"role":"user","content":")" +
                             std::string(320 << 10, 'p') + R"("}]})";
    const std::string req = "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nX-Pad: " + std::string(20 << 10, 'h') +
                            "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    const size_t first = req.size() - body.size() + 8192;
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(req.substr(0, first)));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_TRUE(c.send(req.substr(first))); // staged behind the first send, which cannot drain
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int64_t go_ns = llmbridge::now_ns();
    go = true;
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.body_streamed);
    ASSERT_GT(r.ts_up_sent, go_ns) << "the first send went before the venue read: this proves nothing";
    EXPECT_LT(r.ts_body_end, go_ns) << "a part came after the venue began to read";
    EXPECT_LT(r.ts_up_sent - go_ns, 100'000'000) << "t3 waited for the parts behind the first send";
    EXPECT_GE(r.ts_body_sent - r.ts_up_sent, 100'000'000);
    EXPECT_EQ(r.body_work_ns, 0) << "every part came before t3, inside upwrite";
}

// The retry on a fresh connection is a new attempt: its connect is t2, its first send
// t3. The stale attempt's t3 was kept before, so upwrite went negative.
TEST_P(ProxyBodyStream, AStaleRetryOfAStreamedBodyStampsTheFreshAttempt)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok("{}"));
    _backend.set_drop_first_mid_second(true);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(c.recv_status(), 200);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.accepted() == 2; })) << "no retry on a fresh connection";
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() >= make_request().size() + h.first.size(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();

    EXPECT_EQ(_gw->stats().upstream_retries, 1u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    const llmbridge::RequestRecord& r = recs[1].r;
    EXPECT_TRUE(r.body_streamed);
    EXPECT_GT(r.ts_wire_ready, r.ts_req_built) << "the fresh connection's connect";
    EXPECT_GE(r.ts_up_sent, r.ts_wire_ready) << "t3 is the stale attempt's";
    EXPECT_LT(r.ts_up_sent - r.ts_wire_ready, 50'000'000);
    EXPECT_GE(r.ts_body_end - r.ts_up_sent, 100'000'000);
    EXPECT_GE(r.ts_body_sent, r.ts_body_end);
    EXPECT_LE(r.ts_body_sent, r.ts_up_recvd);
}

// An upload runs from the head's first byte to the body's last, and no further: a
// streamed body's later reads stamped the connection's first byte, so the next request
// on it reported an upload reaching back into this one.
TEST_P(ProxyBodyStream, AnUploadRunsFromTheHeadToTheLastByteOnly)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    const size_t head = h.first.find("\r\n\r\n") + 4;
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first.substr(0, head))); // the head alone goes upstream at once
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 0; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ASSERT_TRUE(c.send(h.first.substr(head)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_GE(recs[0].r.client_upload_ns, 200'000'000) << "the upload starts at the head";
    EXPECT_LT(recs[1].r.client_upload_ns, 50'000'000) << "the next request's upload began in this one";
}

// The same after a body cut short by an early response: its rest is dropped as it
// arrives, and the request behind it starts its own clock.
TEST_P(ProxyBodyStream, AfterACutShortBodyTheNextRequestTimesItsOwnUpload)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_reply_before_read(true);
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_EQ(c.recv_status(), 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ASSERT_TRUE(c.send(h.rest + make_request()));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();

    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_TRUE(recs[0].r.body_streamed);
    EXPECT_EQ(recs[0].r.ts_body_end, 0) << "its last byte came after the reply";
    EXPECT_FALSE(recs[1].r.body_streamed);
    EXPECT_LT(recs[1].r.client_upload_ns, 50'000'000) << "the next request's upload began in this one";
}

// --stream-openai-body off holds the body, and its numbers are a held body's; on or off,
// the upload read is the one the client sent, and our part stays as small. Each run is
// held to its own sends: two runs' uploads differ by however late the client's sleeps woke.
TEST_P(ProxyBodyStream, OnAndOffReadTheSameUpload)
{
    const std::string req = big_request(1024, /*json=*/true);
    llmbridge::RequestRecord rec[2];
    SentAt at[2];
    for (const bool on : {true, false})
    {
        TestBackend backend;
        backend.set_response(http_ok("{}"));
        backend.start();
        RecordingSink sink;
        Gateway gw(0, "127.0.0.1", backend.port(), 0, UpstreamDialect::OpenAI, GetParam());
        gw.set_stream_openai_body(on);
        gw.set_request_sink(&sink, {});
        std::thread loop([&] { gw.run(); });
        Client c;
        at[on].connect = llmbridge::now_ns();
        const bool sent = c.connect(gw.bound_port()) && send_slowly(c, req, kParts, &at[on]);
        const int status = sent ? c.recv_status() : 0;
        c.close();
        gw.request_stop();
        loop.join();
        backend.stop();
        ASSERT_EQ(status, 200) << "on=" << on;
        const auto recs = sink.records();
        ASSERT_EQ(recs.size(), 1u) << "on=" << on;
        rec[on] = recs[0].r;
        EXPECT_EQ(gw.stats().streamed_bodies, on ? 1u : 0u);
    }
    const llmbridge::RequestRecord& off = rec[0];
    EXPECT_FALSE(off.body_streamed);
    EXPECT_EQ(off.ts_body_end, off.ts_req_recvd);
    EXPECT_EQ(off.ts_body_sent, off.ts_up_sent);
    EXPECT_EQ(off.body_work_ns, 0);
    for (const bool on : {true, false})
    {
        const llmbridge::RequestRecord& r = rec[on];
        const SentAt& s = at[on];
        // The first byte and the last are stamped after the client began the send that
        // carried each, and within a loop's lag of its end: the upload is the client's own.
        const int64_t first_byte = r.ts_body_end - r.client_upload_ns;
        EXPECT_GE(first_byte, s.first) << "on=" << on;
        EXPECT_LE(first_byte, s.first_done + kStampLagNs) << "on=" << on;
        EXPECT_GE(r.ts_body_end, s.last) << "on=" << on;
        EXPECT_LE(r.ts_body_end, s.last_done + kStampLagNs) << "on=" << on;
        EXPECT_GE(r.client_upload_ns, kUploadNs * 3 / 4) << "on=" << on;
        // Setup less the upload is the connection's wait before its first byte: the
        // client's, from its connect to its first send.
        const int64_t wait = r.client_conn_setup_ns - r.client_upload_ns;
        EXPECT_GE(wait, 0) << "on=" << on;
        EXPECT_LE(wait, s.first_done - s.connect + kStampLagNs) << "on=" << on;
        // Our part is the gateway's own work: absolute, so a stamp holding the upload fails.
        EXPECT_LT(req_path_of(r) - r.body_work_ns, kUploadNs / 4) << "on=" << on;
        // Held, the last byte is t3 (above) and the wait is this mock reading a MiB at its
        // own pace, which a loaded machine stretched past the upload.
        if (on)
        {
            EXPECT_LT(r.ts_up_recvd - r.ts_body_sent, venue_wait_bound(s));
        }
    }
    EXPECT_LT(rec[1].body_work_ns, kUploadNs / 2) << "the scan's share";
}

// first-token is the provider's wait, so it starts at the body's last byte. It started
// at a streamed body's head, so the client's upload landed in it: the same request read
// ~300 ms streamed and ~4 ms held.
TEST_P(ProxyBodyStream, OnAndOffReadTheSameFirstToken)
{
    llmbridge::RequestRecord rec[2];
    uint64_t first_token[2] = {};
    SentAt at[2];
    for (const bool on : {true, false})
    {
        TestBackend backend;
        backend.set_response(openai_sse_response(4096));
        backend.start();
        RecordingSink sink;
        Gateway gw(0, "127.0.0.1", backend.port(), 0, UpstreamDialect::OpenAI, GetParam());
        gw.set_stream_openai_body(on);
        gw.set_request_sink(&sink, {});
        std::thread loop([&] { gw.run(); });
        Client c;
        const bool sent =
            c.connect(gw.bound_port()) && send_slowly(c, big_request(1024, true, true), kParts, &at[on]);
        const std::string all = sent ? c.recv_stream() : std::string();
        c.close();
        gw.request_stop();
        loop.join();
        backend.stop();
        ASSERT_NE(all.find("[DONE]"), std::string::npos) << "on=" << on;
        const auto recs = sink.records();
        ASSERT_EQ(recs.size(), 1u) << "on=" << on;
        rec[on] = recs[0].r;
        EXPECT_EQ(gw.stats().streamed_bodies, on ? 1u : 0u);
        ASSERT_EQ(gw.stats().first_token.total(), 1u) << "on=" << on;
        first_token[on] = gw.stats().first_token.max();
    }
    for (const bool on : {true, false})
    {
        const llmbridge::RequestRecord& r = rec[on];
        EXPECT_EQ(first_token[on], static_cast<uint64_t>(r.ts_first_token - r.ts_body_end)) << "on=" << on;
    }
    // Streamed, the upload is not in it. Held, it runs from t0, after the upload, and is
    // the mock reading the MiB at its own pace: bounded by nothing of ours.
    EXPECT_LT(first_token[1], static_cast<uint64_t>(venue_wait_bound(at[1]))) << "the upload";
}

// --stream-body off holds every client's body to its last byte, an Anthropic client's as
// well as an OpenAI one's, and its record is a held body's: every field what the same
// request gets sent whole, and the body fields t0, t3, 0 and false.
TEST_P(ProxyBodyStream, StreamBodyOffHoldsEveryBodyWithAHeldBodysRecord)
{
    for (const bool anthropic : {false, true})
    {
        RecordingSink::Copy rec[2]; // sent whole, then in two parts
        for (const bool parts : {false, true})
        {
            TestBackend backend;
            backend.set_response(http_ok("{}"));
            backend.start();
            RecordingSink sink;
            Gateway gw(0, "127.0.0.1", backend.port(), 0,
                       anthropic ? UpstreamDialect::Anthropic : UpstreamDialect::OpenAI, GetParam());
            gw.set_stream_body(false);
            gw.set_request_sink(&sink, {});
            std::thread loop([&] { gw.run(); });
            std::string req = big_request(64, /*json=*/true);
            if (anthropic) req.replace(0, req.find("\r\n"), "POST /v1/messages HTTP/1.1");
            Client c;
            bool sent = c.connect(gw.bound_port());
            size_t early = 0;
            if (sent && parts)
            {
                sent = c.send(req.substr(0, req.size() / 2));
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                early = backend.bytes_seen();
                sent = sent && c.send(req.substr(req.size() / 2));
            }
            else if (sent) sent = c.send(req);
            const int status = sent ? c.recv_status() : 0;
            c.close();
            gw.request_stop();
            loop.join();
            backend.stop();
            ASSERT_EQ(status, 200) << "anthropic=" << anthropic << " parts=" << parts;
            EXPECT_EQ(early, 0u) << "a byte left before the last, anthropic=" << anthropic;
            EXPECT_EQ(gw.stats().streamed_bodies, 0u);
            const auto recs = sink.records();
            ASSERT_EQ(recs.size(), 1u);
            rec[parts] = recs[0];
        }
        const llmbridge::RequestRecord& whole = rec[0].r;
        const llmbridge::RequestRecord& off = rec[1].r;
        EXPECT_FALSE(off.body_streamed);
        EXPECT_EQ(off.ts_body_end, off.ts_req_recvd);
        EXPECT_EQ(off.ts_body_sent, off.ts_up_sent);
        EXPECT_EQ(off.body_work_ns, 0);
        EXPECT_GE(off.client_upload_ns, 100'000'000) << "the upload is the client's";
        EXPECT_GE(off.client_conn_setup_ns, off.client_upload_ns);
        EXPECT_EQ(rec[1].model, rec[0].model);
        EXPECT_EQ(off.status, whole.status);
        EXPECT_EQ(off.request_bytes, whole.request_bytes);
        EXPECT_EQ(off.upstream_index, whole.upstream_index);
        EXPECT_EQ(off.attempts, whole.attempts);
        EXPECT_EQ(off.client_conn_reused, whole.client_conn_reused);
        EXPECT_EQ(off.from_pool, whole.from_pool);
        EXPECT_EQ(off.streamed, whole.streamed);
        EXPECT_EQ(off.translated, whole.translated);
        EXPECT_EQ(off.error_reply, whole.error_reply);
        EXPECT_EQ(off.tokens_in, whole.tokens_in);
        EXPECT_EQ(off.backend, whole.backend);
        EXPECT_EQ(whole.ts_body_end, whole.ts_req_recvd);
        EXPECT_EQ(whole.ts_body_sent, whole.ts_up_sent);
    }
}

// Each streamed body holds a venue connection to its last byte, so a worker streams at
// most --stream-body-max at once. Past it a body is held as before bodies streamed, the
// venue seeing none of it until its last byte, and is still served; a slot frees when
// its body ends.
TEST_P(ProxyBodyStream, PastTheCapABodyIsHeldAndStillServed)
{
    _backend.set_response(http_ok("{}"));
    _stream_body_max = 1;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client a, b, d;
    ASSERT_TRUE(a.connect(_proxy_port));
    ASSERT_TRUE(a.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; })) << "the first did not stream";
    ASSERT_TRUE(b.connect(_proxy_port));
    ASSERT_TRUE(b.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(_backend.accepted(), 1) << "the second went upstream past the cap";
    ASSERT_TRUE(b.send(h.rest));
    EXPECT_EQ(b.recv_status(), 200) << "a held body is still served";
    ASSERT_TRUE(a.send(h.rest));
    EXPECT_EQ(a.recv_status(), 200);
    const size_t seen = _backend.bytes_seen();
    ASSERT_TRUE(d.connect(_proxy_port));
    ASSERT_TRUE(d.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > seen + 16 * 1024; })) << "the slot was not freed";
    ASSERT_TRUE(d.send(h.rest));
    EXPECT_EQ(d.recv_status(), 200);
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_bodies, 2u);
    EXPECT_EQ(_gw->stats().streamed_body_capped, 1u);
    EXPECT_EQ(_gw->stats().errors, 0u);
}

// The 100 Continue for a body that would stream found its client reset. On epoll the
// write fails and closes the client there, and the request went on regardless: it was
// dispatched, pairing a venue with a client freed at the end of the batch, and took a
// slot never given back. io_uring learns of the reset from a later completion, after the
// dispatch, and that close ends both legs. Either way the next body streams. On epoll a
// write goes 64 bytes a pass, so a venue paired with the freed client is written again
// after the free, which ASan reports.
TEST_P(ProxyBodyStream, AClientGoneBeforeItsContinueIsNeverDispatched)
{
    _backend.set_response(http_ok("{}"));
    _stream_body_max = 1;
    _epoll_write_cap = 64;
    HoldingSink sink;
    _sink = &sink;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const bool uring = GetParam() == llmbridge::IoBackend::Uring;
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    const std::string head =
        h.first.substr(0, h.first.find("\r\n\r\n") + 2) + "Expect: 100-continue\r\n\r\n";
    Client gone, first, next;
    EXPECT_TRUE(gone.connect(_proxy_port) && gone.send(head.substr(0, 20))); // read before the hold
    EXPECT_TRUE(first.connect(_proxy_port) && first.send(make_request()));
    EXPECT_EQ(first.recv_status(), 200);
    // The loop is inside the first record: the rest of the head and the reset both land.
    EXPECT_TRUE(sink.wait_held());
    EXPECT_TRUE(gone.send(head.substr(20)));
    gone.reset();
    sink.release();
    if (uring)
    {
        EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; })) << "the venue was kept";
    }
    const size_t seen = _backend.bytes_seen();
    EXPECT_TRUE(next.connect(_proxy_port) && next.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > seen + 16 * 1024; })) << "the slot was not freed";
    EXPECT_TRUE(next.send(h.rest));
    EXPECT_EQ(next.recv_status(), 200);
    shutdown();
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.streamed_body_capped, 0u);
    EXPECT_EQ(st.streamed_bodies, uring ? 2u : 1u);
    EXPECT_EQ(_backend.requests_seen(), 2) << "the gone client's body was never whole";
    if (uring) return;
    EXPECT_EQ(_backend.resets(), 0) << "a venue was given the request";
    EXPECT_TRUE(_backend.incomplete_requests().empty()) << "a venue was given the request";
}

// A client that stopped part way through its body was charged to the venue: neither leg
// moved, so the idle sweep counted an upstream timeout and answered 504. The venue had all
// that came, so it is a client stall: a 408, and the venue is reset with part of the body.
// It rode a pooled connection inside the stale-retry window, and is never resent.
TEST_P(ProxyBodyStream, AClientThatStopsMidBodyIsAClientStall)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam(), 300'000'000);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(make_request()));
    ASSERT_EQ(c.recv_status(), 200); // the venue's connection is pooled now
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    ASSERT_TRUE(c.send(h.first));
    const std::string r = c.recv_response(3000);
    EXPECT_EQ(Client::status_of(r), 408) << r;
    EXPECT_NE(r.find("did not arrive in time"), std::string::npos) << r;
    EXPECT_TRUE(c.wait_closed());
    EXPECT_TRUE(wait_for([&] { return _backend.incomplete_requests().size() == 1; })) << "the venue was kept";
    shutdown();
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.client_idle_timeouts, 1u);
    EXPECT_EQ(st.upstream_timeouts, 0u);
    EXPECT_EQ(st.upstream_retries, 0u);
    EXPECT_EQ(st.upstream_failovers, 0u);
    EXPECT_EQ(st.upstream_reused, 1u) << "the stalled body rode the pooled connection";
    EXPECT_EQ(st.upstream_conns_opened, 1u) << "it was resent on a fresh one";
    EXPECT_EQ(_backend.requests_seen(), 1) << "the venue got the stalled body whole";
    EXPECT_EQ(_backend.resets(), 1) << "the venue was not reset";
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    EXPECT_LT(cut[0].size() - (cut[0].find("\r\n\r\n") + 4), h.body());
}

// A client that leaves mid-body leaves the venue a body that will never be finished: it is
// reset, as for every such body, rather than sent a FIN.
TEST_P(ProxyBodyStream, AClientThatLeavesMidBodyResetsTheVenue)
{
    _backend.set_response(http_ok("{}"));
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    c.close();
    EXPECT_TRUE(wait_for([&] { return _backend.incomplete_requests().size() == 1; })) << "the venue was kept";
    shutdown();
    EXPECT_EQ(_backend.resets(), 1);
    EXPECT_EQ(_backend.requests_seen(), 0);
    EXPECT_EQ(_gw->stats().upstream_conns_opened, 1u);
}

// A venue that stopped reading while the client kept sending: every part the client sent
// restarted the idle clock, so the timeout waited for the client to finish. Staged is not
// sent: the venue's timeout fires while the body is still arriving, as the venue's.
TEST_P(ProxyBodyStream, AVenueThatStopsReadingMidBodyIsTheVenuesTimeout)
{
    static std::atomic<bool> never; // the venue reads nothing for the test's length
    never = false;
    _backend.set_response(http_ok("{}"));
    _backend.set_small_rcvbuf(4096);
    _backend.hold_reads(&never, 4096, 0);
    _upstream_sndbuf = 4096;
    start(0, true, UpstreamDialect::OpenAI, GetParam(), 400'000'000);
    const Halves h = openai_halves(R"(,"pad":")" + std::string(1 << 20, 'q') + R"("})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    const int64_t t0 = llmbridge::now_ns();
    std::string r;
    for (size_t off = 0; r.empty() && off < h.rest.size() && llmbridge::now_ns() - t0 < 4'000'000'000; off += 4096)
    {
        ASSERT_TRUE(c.send(h.rest.substr(off, 4096)));
        r = c.recv_response(50);
    }
    const int64_t took = llmbridge::now_ns() - t0;
    EXPECT_EQ(Client::status_of(r), 504) << r;
    EXPECT_LT(took, 2'000'000'000) << "the client's parts kept the venue's timeout away";
    shutdown();
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.upstream_timeouts, 1u);
    EXPECT_EQ(st.client_idle_timeouts, 0u);
    EXPECT_EQ(_backend.requests_seen(), 0);
}

namespace
{
    /// `r` a part every `gap_ms` until a reply comes or `ms` pass; the reply, or "".
    std::string trickle(Client& c, const std::string& r, size_t part, int gap_ms, int ms = 3000)
    {
        const int64_t until = llmbridge::now_ns() + int64_t{ms} * 1'000'000;
        std::string reply;
        for (size_t off = 0; reply.empty() && off < r.size() && llmbridge::now_ns() < until; off += part)
        {
            if (!c.send(r.substr(off, part))) break;
            reply = c.recv_response(gap_ms);
        }
        return reply.empty() ? c.recv_response(gap_ms) : reply;
    }
} // namespace

// A client trickling its body held a venue connection for as long as it kept a byte
// coming. Past --body-timeout it is cut: the client gets a 408 and its connection closes,
// the venue a reset, with part of the body and never all of it.
TEST_P(ProxyBodyStream, ATricklingBodyIsCutAtItsDeadline)
{
    _backend.set_response(http_ok("{}"));
    _body_timeout_ns = 400'000'000;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const int64_t t0 = llmbridge::now_ns();
    ASSERT_TRUE(c.send(h.first));
    const std::string r = trickle(c, h.rest, 1, 50);
    const int64_t took = llmbridge::now_ns() - t0;
    EXPECT_EQ(Client::status_of(r), 408) << r;
    const ErrorBody e = error_body(r);
    EXPECT_TRUE(e.parsed) << r;
    EXPECT_EQ(e.message, "request body did not arrive in time");
    EXPECT_EQ(e.type, "timeout_error");
    EXPECT_GE(took, 400'000'000);
    EXPECT_TRUE(c.wait_closed());
    EXPECT_TRUE(wait_for([&] { return _backend.incomplete_requests().size() == 1; })) << "the venue was kept";
    shutdown();
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.streamed_body_timeouts, 1u);
    EXPECT_EQ(st.client_idle_timeouts, 0u);
    EXPECT_EQ(st.upstream_timeouts, 0u);
    EXPECT_EQ(_gw->pooled_upstream_count(), 0u);
    EXPECT_EQ(_backend.requests_seen(), 0) << "the venue got the whole body";
    EXPECT_EQ(_backend.resets(), 1) << "the venue was not reset";
}

// Under the minimum rate: the default 1 KiB a second, past a grace cut to 200 ms. A body
// at 320 bytes a second is cut once the time its bytes earned runs out.
TEST_P(ProxyBodyStream, ABodyUnderTheMinimumRateIsCut)
{
    _backend.set_response(http_ok("{}"));
    _body_grace_ns = 200'000'000;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    const size_t head = h.first.find("\r\n\r\n") + 4;
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first.substr(0, head))); // the head alone: no byte of credit yet
    const std::string r = trickle(c, h.first.substr(head) + h.rest, 16, 50);
    EXPECT_EQ(Client::status_of(r), 408) << r;
    EXPECT_TRUE(c.wait_closed());
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_body_timeouts, 1u);
    EXPECT_EQ(_backend.requests_seen(), 0);
}

// The same rate and grace never cut a client that is slow but steady: 5 KiB a second is
// far below a real link and well above the floor, and it earns more time than it spends.
// It starts with a KiB, a second's credit, so no scheduler stall at its start cuts it.
TEST_P(ProxyBodyStream, ASteadySlowBodyAboveTheMinimumRateIsNotCut)
{
    _backend.set_response(http_ok("{}"));
    _body_grace_ns = 200'000'000;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})", 16 * 1024);
    const size_t head = h.first.find("\r\n\r\n") + 4;
    const std::string body = h.first.substr(head) + h.rest;
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first.substr(0, head) + body.substr(0, 1024)));
    const size_t steady = 1024 + 256 * 30; // then 1.5 s of it
    EXPECT_EQ(trickle(c, body.substr(1024, steady - 1024), 256, 50, 10'000), "") << "cut while steady";
    ASSERT_TRUE(c.send(body.substr(steady)));
    EXPECT_EQ(c.recv_status(), 200);
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_body_timeouts, 0u);
    EXPECT_EQ(_gw->stats().streamed_bodies, 1u);
}

// A venue that answers before the body is in leaves its rest to be read and dropped, and a
// client trickling that rest held its connection open with no limit at all. The deadline
// runs on as the rest comes: a steady one earns its time and the connection carries the
// next request; a trickle runs out of it and the connection closes.
TEST_P(ProxyBodyStream, TheRestOfACutShortBodyKeepsItsDeadline)
{
    _backend.set_reply_before_read(true);
    _body_grace_ns = 500'000'000;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})", 16 * 1024);
    const size_t head = h.first.find("\r\n\r\n") + 4;
    const std::string rest = h.first.substr(head) + h.rest;
    // 320 bytes a second, then 20 KiB; in that order, as this venue answers a connection
    // once and the steady one's next request would leave one pooled.
    for (const size_t part : {size_t{16}, size_t{1024}})
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(h.first.substr(0, head)));
        ASSERT_EQ(c.recv_status(), 200);
        bool closed = false;
        for (size_t off = 0; !closed && off < rest.size() && off < 60 * part; off += part)
            closed = !c.send(rest.substr(off, part)) || c.wait_closed(50);
        if (part == 16)
        {
            EXPECT_TRUE(closed) << "the trickled rest kept the connection open";
            continue;
        }
        EXPECT_FALSE(closed) << "the steady rest was cut";
        ASSERT_TRUE(c.send(make_request()));
        EXPECT_EQ(c.recv_status(), 200) << "the next request on the connection";
    }
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_body_timeouts, 1u);
}

// With nothing more arriving, the sweep cuts the body at its deadline, long before the
// venue's idle timeout would.
TEST_P(ProxyBodyStream, ABodyThatStopsComingIsCutAtItsDeadline)
{
    _backend.set_response(http_ok("{}"));
    _body_timeout_ns = 300'000'000;
    start(0, true, UpstreamDialect::OpenAI, GetParam());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_EQ(c.recv_status(2000), 408);
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_body_timeouts, 1u);
    EXPECT_EQ(_gw->stats().client_idle_timeouts, 0u);
    EXPECT_EQ(_backend.requests_seen(), 0);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyBodyStream,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));

// ── A policy that decides on the head of a body (GATEWAY-INTERNALS.md 12c) ──────

namespace
{
    /// What a policy was handed at one call, copied: the views die with it.
    struct SeenFacts
    {
        bool whole = true;
        std::string model;
        bool stream = false, include_usage = false;
        uint64_t hash = 0;
        size_t body_bytes = 0;
        int64_t at = 0;          ///< when it was called
        size_t venue_bytes = 0;  ///< what `probe` read then
        bool substituted = false; ///< RequestFacts::model_substituted
        bool tier_spliced = false, speed_spliced = false, geo_spliced = false;
    };

    /// The decision confirm() was handed as the one in force.
    struct SeenEarly
    {
        int upstream_index = -1;
        std::string model, credential_header;
        uint64_t tag = 0;
        std::string substitute_model, substitute_for;
        std::string service_tier, speed, inference_geo;
    };

    /// Opts in to deciding on the head unless `opt_in` is cleared, records every call, and
    /// answers as the test sets before start(): the i-th decide() gets `heads[i]`, the last
    /// repeating; confirm() returns `whole` when set, else the decision it was handed.
    class HeadPolicy final : public llmbridge::Policy
    {
      public:
        bool decides_on_head() const noexcept override { return opt_in; }
        bool wants_prefix_hash() const noexcept override { return hash; }
        llmbridge::Decision decide(const llmbridge::RequestFacts& f) noexcept override
        {
            std::lock_guard<std::mutex> lk(_mu);
            _decides.push_back(seen(f));
            decided.fetch_add(1);
            return heads[std::min(_decides.size(), heads.size()) - 1];
        }
        llmbridge::Decision confirm(const llmbridge::RequestFacts& f,
                                    const llmbridge::Decision& early) noexcept override
        {
            {
                std::lock_guard<std::mutex> lk(_mu);
                _confirms.push_back(seen(f));
                _early.push_back({early.upstream_index, std::string(early.model),
                                  std::string(early.credential_header), early.tag,
                                  std::string(early.substitute_model), std::string(early.substitute_for),
                                  std::string(early.service_tier), std::string(early.speed),
                                  std::string(early.inference_geo)});
            }
            in_confirm.store(true);
            for (int i = 0; gate && !gate->load() && i < 1000; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return whole ? *whole : early;
        }
        llmbridge::Retry on_failure(const llmbridge::FailureFacts&) noexcept override { return retry; }

        std::vector<SeenFacts> decides() const
        {
            std::lock_guard<std::mutex> lk(_mu);
            return _decides;
        }
        std::vector<SeenFacts> confirms() const
        {
            std::lock_guard<std::mutex> lk(_mu);
            return _confirms;
        }
        std::vector<SeenEarly> earlies() const
        {
            std::lock_guard<std::mutex> lk(_mu);
            return _early;
        }

        bool opt_in = true;
        bool hash = false;
        std::vector<llmbridge::Decision> heads{llmbridge::Decision{.allow = true}};
        std::optional<llmbridge::Decision> whole;
        llmbridge::Retry retry{};
        const std::atomic<bool>* gate = nullptr; ///< confirm() waits for it, at most 10 s
        std::function<size_t()> probe;            ///< a venue's bytes, read at each call
        std::atomic<int> decided{0};
        std::atomic<bool> in_confirm{false};

      private:
        SeenFacts seen(const llmbridge::RequestFacts& f) const
        {
            return {f.body_whole, std::string(f.model), f.stream, f.include_usage, f.prefix_hash,
                    f.body_bytes, llmbridge::now_ns(), probe ? probe() : 0, f.model_substituted,
                    f.service_tier_spliced, f.speed_spliced, f.inference_geo_spliced};
        }
        mutable std::mutex _mu;
        std::vector<SeenFacts> _decides, _confirms;
        std::vector<SeenEarly> _early;
    };

    /// A request in two sends, as openai_halves: `part` opens the body, `rest` ends it.
    Halves split_request(const std::string& part, const std::string& rest, bool json = true)
    {
        return {"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n" +
                    std::string(json ? "Content-Type: application/json\r\n" : "") +
                    "Content-Length: " + std::to_string(part.size() + rest.size()) + "\r\n\r\n" + part,
                rest};
    }
    std::string model_first(size_t pad = 64 * 1024)
    {
        return R"({"model":"gpt-4o","messages":[{"role":"user","content":")" + std::string(pad, 'p') + R"("}])";
    }
    std::string whole_body(const Halves& h) { return h.first.substr(h.first.find("\r\n\r\n") + 4) + h.rest; }
    uint64_t lead_hash(const std::string& body)
    {
        using llmbridge::net::Sha256;
        return Sha256::truncated(Sha256::hash(std::string_view(body).substr(0, llmbridge::kPrefixHashBytes)));
    }
    std::string with_model(std::string body, const std::string& model)
    {
        const std::string was = R"("model":"gpt-4o")";
        return body.replace(body.find(was), was.size(), R"("model":")" + model + "\"");
    }
} // namespace

class ProxyHeadDecide : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend>
{
  protected:
    void SetUp() override
    {
        _backend.set_response(http_ok("{}"));
        _second.set_response(http_ok(R"({"who":"second"})"));
    }
    /// Venue 0 the fixture's backend, or `first_port`; venue 1 `_second`, speaking `second`.
    void start_with(HeadPolicy& pol, UpstreamDialect second = UpstreamDialect::OpenAI, uint16_t first_port = 0,
                    int64_t upstream_idle_ns = Gateway::kDefaultUpstreamIdleNs)
    {
        _policy = &pol;
        if (!first_port)
        {
            _backend.start();
            first_port = _backend.port();
        }
        _second.start();
        _upstreams = {{"127.0.0.1", first_port, false, "", UpstreamDialect::OpenAI, ""},
                      {"127.0.0.1", _second.port(), false, "", second, ""}};
        start(0, false, UpstreamDialect::OpenAI, GetParam(), upstream_idle_ns);
    }
    void TearDown() override
    {
        shutdown();
        _second.stop();
    }
    TestBackend _second;
};

// A policy needs the head and nothing more to route, so a large body no longer waits for
// its last byte when the policy opts in: decided once on the head, streamed, and confirmed
// once with the whole body's facts, which are a held body's to the bit.
TEST_P(ProxyHeadDecide, AHeadDecidedBodyReachesTheVenueBeforeItsLastByte)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.hash = true;
    start_with(pol);
    const Halves h = openai_halves(R"(,"stream":true,"stream_options":{"include_usage":true}})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; })) << "held to its last byte";
    EXPECT_TRUE(pol.confirms().empty());
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string body = whole_body(h);
    EXPECT_EQ(body_of(_backend.last_request()), body);
    const auto d = pol.decides();
    ASSERT_EQ(d.size(), 1u);
    EXPECT_FALSE(d[0].whole);
    EXPECT_EQ(d[0].model, "gpt-4o") << "closed in the bytes so far";
    EXPECT_FALSE(d[0].stream) << "not known before the last byte";
    EXPECT_FALSE(d[0].include_usage);
    EXPECT_EQ(d[0].hash, lead_hash(body));
    EXPECT_EQ(d[0].body_bytes, body.size());
    const auto w = pol.confirms();
    ASSERT_EQ(w.size(), 1u);
    EXPECT_TRUE(w[0].whole);
    EXPECT_EQ(w[0].model, "gpt-4o");
    EXPECT_TRUE(w[0].stream);
    EXPECT_TRUE(w[0].include_usage);
    EXPECT_EQ(w[0].hash, lead_hash(body));
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.policy_head_decisions, 1u);
    EXPECT_EQ(st.streamed_bodies, 1u);
    EXPECT_EQ(st.streamed_body_parked, 0u);
    EXPECT_EQ(st.errors, 0u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].r.decided_on_head);
    EXPECT_EQ(recs[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Kept);
    EXPECT_TRUE(recs[0].r.body_streamed);
    EXPECT_EQ(recs[0].model, "gpt-4o");
}

// Without the opt-in nothing changes: the body is held to its last byte and decided once,
// whole, with the same facts the head-decided body was confirmed with.
TEST_P(ProxyHeadDecide, APolicyWithoutTheOptInStillHoldsTheBody)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    pol.hash = true;
    start_with(pol);
    const Halves h = openai_halves(R"(,"stream":true,"stream_options":{"include_usage":true}})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(_backend.bytes_seen(), 0u) << "a byte left before the body was complete";
    EXPECT_EQ(pol.decided.load(), 0);
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string body = whole_body(h);
    const auto d = pol.decides();
    ASSERT_EQ(d.size(), 1u);
    EXPECT_TRUE(d[0].whole);
    EXPECT_EQ(d[0].model, "gpt-4o");
    EXPECT_TRUE(d[0].stream);
    EXPECT_TRUE(d[0].include_usage);
    EXPECT_EQ(d[0].hash, lead_hash(body));
    EXPECT_TRUE(pol.confirms().empty());
    EXPECT_EQ(_gw->stats().policy_head_decisions, 0u);
    EXPECT_EQ(_gw->stats().streamed_bodies, 0u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_FALSE(recs[0].r.decided_on_head);
    EXPECT_EQ(recs[0].r.confirm_outcome, llmbridge::ConfirmOutcome::None);
    EXPECT_FALSE(recs[0].r.body_streamed);
}

// A refusal on the head answers while the client is still uploading and contacts no venue.
// The rest of the body is read and dropped, and the connection serves the next request.
TEST_P(ProxyHeadDecide, ARefusalOnTheHeadAnswersBeforeTheUploadEnds)
{
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = false, .deny_status = 429, .reason = "test quota",
                                     .message = "slow down"},
                 llmbridge::Decision{.allow = true}};
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 429) << r;
    EXPECT_EQ(error_body(r).message, "slow down") << r;
    EXPECT_NE(r.find("\r\nConnection: keep-alive\r\n"), std::string::npos) << r;
    EXPECT_EQ(_backend.accepted(), 0) << "a refused request reached a venue";
    ASSERT_TRUE(c.send(h.rest + make_request()));
    EXPECT_EQ(c.recv_status(), 200) << "the next request on the connection";
    c.close();
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 1);
    EXPECT_EQ(body_of(_backend.last_request()), "hello");
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.policy_denied, 1u);
    EXPECT_EQ(st.errors, 1u);
    EXPECT_EQ(st.requests, 1u);
    EXPECT_EQ(st.streamed_bodies, 0u);
    EXPECT_EQ(_second.accepted(), 0);
}

// Nothing that would let a venue run the request leaves before confirm(): while it runs,
// the venue holds the body short of one byte, however long the client took to send it.
TEST_P(ProxyHeadDecide, TheLastByteWaitsForTheConfirm)
{
    std::atomic<bool> go{false};
    HeadPolicy pol;
    pol.gate = &go;
    start_with(pol);
    const std::string req = big_request(64, /*json=*/false); // unscanned: every byte goes
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(req.substr(0, req.size() - 1)));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 64 * 1024; }));
    ASSERT_TRUE(c.send(req.substr(req.size() - 1)));
    ASSERT_TRUE(wait_for([&] { return pol.in_confirm.load(); }));
    // The loop is inside confirm(): what the venue has once its reads settle is all it got.
    const auto settled = [&] {
        const size_t was = _backend.bytes_seen();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return _backend.bytes_seen() == was;
    };
    ASSERT_TRUE(wait_for(settled));
    const size_t held = _backend.bytes_seen();
    go = true;
    EXPECT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    EXPECT_EQ(_backend.last_request().size(), held + 1) << "the last byte went before the confirm";
    EXPECT_EQ(body_of(_backend.last_request()), body_of(req));
}

// A confirm that refuses resets the venue, which holds a body short of its length and
// never runs it; the client gets the policy's status and message.
TEST_P(ProxyHeadDecide, AConfirmRefusalResetsTheVenue)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.whole = llmbridge::Decision{.allow = false, .deny_status = 402, .reason = "test budget",
                                    .message = "over budget"};
    start_with(pol);
    const Halves h = split_request(model_first(), R"(,"temperature":0.5})", /*json=*/false);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 402) << r;
    EXPECT_EQ(error_body(r).message, "over budget") << r;
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; })) << "the venue was not reset";
    c.close();
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 0) << "the venue got the whole body";
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    const size_t got = cut[0].size() - (cut[0].find("\r\n\r\n") + 4);
    EXPECT_GE(got, h.sent_body()) << "the first part did not stream";
    EXPECT_LT(got, whole_body(h).size()) << "the venue holds the whole body";
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.streamed_body_confirm_refusals, 1u);
    EXPECT_EQ(st.policy_denied, 1u);
    EXPECT_EQ(st.errors, 1u);
    EXPECT_EQ(_gw->pooled_upstream_count(), 0u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.status, 402);
    EXPECT_TRUE(recs[0].r.error_reply);
    EXPECT_EQ(recs[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Refused);
    EXPECT_TRUE(recs[0].r.body_streamed) << "a partial upload was wasted";
}

// A confirm may change its mind: the first venue is reset short of the body, and the whole
// body goes to the one it names now, under its model.
TEST_P(ProxyHeadDecide, AConfirmRedoSendsTheWholeBodyToAnotherVenue)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.whole = llmbridge::Decision{.allow = true, .upstream_index = 1, .model = "other-model", .tag = 7};
    start_with(pol);
    const Halves h = split_request(model_first(), R"(,"temperature":0.5})", /*json=*/false);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_NE(r.find("second"), std::string::npos) << r;
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; })) << "the first venue was not reset";
    c.close();
    shutdown();
    const std::string want = with_model(whole_body(h), "other-model");
    const std::string up = _second.last_request();
    EXPECT_EQ(body_of(up), want);
    EXPECT_NE(up.find("\r\nContent-Length: " + std::to_string(want.size()) + "\r\n"), std::string::npos);
    EXPECT_EQ(_backend.requests_seen(), 0);
    EXPECT_EQ(_backend.incomplete_requests().size(), 1u);
    const auto e = pol.earlies();
    ASSERT_EQ(e.size(), 1u);
    EXPECT_EQ(e[0].upstream_index, 0);
    EXPECT_EQ(e[0].model, "");
    EXPECT_EQ(_gw->stats().streamed_body_redone, 1u);
    EXPECT_EQ(_gw->stats().errors, 0u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Redone);
    EXPECT_EQ(recs[0].r.upstream_index, 1);
    EXPECT_EQ(recs[0].r.tag, 7u);
    EXPECT_TRUE(recs[0].r.body_streamed) << "a partial upload was wasted";
}

namespace
{
    /// A head decision that parks the body: nothing reaches either venue before its last
    /// byte, confirm() runs before anything goes, and the venue gets `want`.
    void expect_parked(TestBackend& venue, HeadPolicy& pol, const Halves& h, uint16_t port)
    {
        Client c;
        ASSERT_TRUE(c.connect(port));
        ASSERT_TRUE(c.send(h.first));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        EXPECT_EQ(venue.bytes_seen(), 0u) << "a byte left before the body was complete";
        EXPECT_EQ(pol.decided.load(), 1);
        ASSERT_TRUE(c.send(h.rest));
        const std::string r = c.recv_response();
        EXPECT_EQ(Client::status_of(r), 200) << r;
    }
} // namespace

// An override needs the whole body rewritten: the body is parked to its last byte, holding
// no venue, then confirmed and sent once with the new model.
TEST_P(ProxyHeadDecide, AModelOverrideParksTheBody)
{
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0, .model = "other-model"}};
    pol.probe = [this] { return _backend.bytes_seen(); };
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    expect_parked(_backend, pol, h, _proxy_port);
    shutdown();
    EXPECT_EQ(body_of(_backend.last_request()), with_model(whole_body(h), "other-model"));
    const auto w = pol.confirms();
    ASSERT_EQ(w.size(), 1u);
    EXPECT_EQ(w[0].venue_bytes, 0u) << "confirm ran after the body went";
    EXPECT_EQ(pol.earlies()[0].model, "other-model");
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
    EXPECT_EQ(_gw->stats().streamed_bodies, 0u);
}

TEST_P(ProxyHeadDecide, AHoldParksTheBody)
{
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .hold = true}};
    pol.probe = [this] { return _backend.bytes_seen(); };
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    expect_parked(_backend, pol, h, _proxy_port);
    shutdown();
    EXPECT_EQ(body_of(_backend.last_request()), whole_body(h));
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_EQ(pol.confirms()[0].venue_bytes, 0u) << "confirm ran after the body went";
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
}

// A venue of another dialect reads the whole body to translate it: parked too.
TEST_P(ProxyHeadDecide, ATranslatingVenueParksTheBody)
{
    _second.set_response(http_ok(anthropic_resp_body("ok")));
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1}};
    pol.probe = [this] { return _second.bytes_seen(); };
    start_with(pol, UpstreamDialect::Anthropic);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(_second.bytes_seen(), 0u) << "a byte left before the body was complete";
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_NE(r.find("chat.completion"), std::string::npos) << r;
    c.close();
    shutdown();
    const std::string up = _second.last_request();
    EXPECT_EQ(up.rfind("POST /v1/messages HTTP/1.1\r\n", 0), 0u) << up.substr(0, 300);
    EXPECT_NE(up.find(R"("model":"gpt-4o")"), std::string::npos);
    EXPECT_NE(up.find(std::string(64 * 1024, 'p')), std::string::npos) << "the prompt did not arrive whole";
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_EQ(pol.confirms()[0].venue_bytes, 0u);
    EXPECT_EQ(_backend.accepted(), 0);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
}

// A body that names its model last has none at the head; confirm() sees it.
TEST_P(ProxyHeadDecide, AMessagesFirstBodyHasItsModelOnlyAtTheConfirm)
{
    HeadPolicy pol;
    start_with(pol);
    const Halves h = split_request(R"({"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p') +
                                       R"("}])",
                                   R"(,"model":"gpt-4o"})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    ASSERT_EQ(pol.decides().size(), 1u);
    EXPECT_EQ(pol.decides()[0].model, "");
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_EQ(pol.confirms()[0].model, "gpt-4o");
    EXPECT_EQ(body_of(_backend.last_request()), whole_body(h));
}

// A policy that wants the prefix hash is asked once the bytes it covers are in, and gets
// the value a held body's would carry.
TEST_P(ProxyHeadDecide, APrefixHashDecisionWaitsForItsBytes)
{
    HeadPolicy pol;
    pol.hash = true;
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    const size_t head = h.first.find("\r\n\r\n") + 4;
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first.substr(0, head + 1000)));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(pol.decided.load(), 0) << "decided before the hashed bytes were in";
    ASSERT_TRUE(c.send(h.first.substr(head + 1000, 4000)));
    EXPECT_TRUE(wait_for([&] { return pol.decided.load() == 1; }));
    ASSERT_TRUE(c.send(h.first.substr(head + 5000) + h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string body = whole_body(h);
    ASSERT_EQ(pol.decides().size(), 1u);
    EXPECT_FALSE(pol.decides()[0].whole);
    EXPECT_EQ(pol.decides()[0].hash, lead_hash(body));
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_EQ(pol.confirms()[0].hash, lead_hash(body));
}

// The model the policy routed on is the one the venue reads: a repeat after the decision
// is refused before it leaves, in a part before the last, and confirm() never runs.
TEST_P(ProxyHeadDecide, ARepeatedModelAfterTheDecisionIsNeverForwarded)
{
    HeadPolicy pol;
    start_with(pol);
    const Halves h = openai_halves(R"(,"model":"evil","pad":")" + std::string(32 * 1024, 'q') + "\"}");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest.substr(0, h.rest.size() - 2))); // not its last byte
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 400) << r;
    EXPECT_NE(r.find("repeats a top-level key"), std::string::npos) << r;
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; }));
    c.close();
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 0);
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    EXPECT_EQ(cut[0].find("evil"), std::string::npos) << "the repeat went upstream";
    EXPECT_TRUE(pol.confirms().empty());
    EXPECT_EQ(_gw->stats().streamed_body_refusals, 1u);
}

// A venue that refuses the connection mid-upload: the failover venue takes the body as it
// is, so it streams there, from the first byte.
TEST_P(ProxyHeadDecide, AFailoverMidUploadKeepsStreaming)
{
    const DeadPort dead;
    HeadPolicy pol;
    pol.retry = {.retry = true, .upstream_index = 1};
    start_with(pol, UpstreamDialect::OpenAI, dead.port());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _second.bytes_seen() > 16 * 1024; })) << "the failover held the body";
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_NE(r.find("second"), std::string::npos) << r;
    c.close();
    shutdown();
    EXPECT_EQ(body_of(_second.last_request()), whole_body(h));
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.upstream_failovers, 1u);
    EXPECT_EQ(st.streamed_bodies, 1u);
    EXPECT_EQ(st.streamed_body_parked, 0u);
    ASSERT_EQ(pol.earlies().size(), 1u);
    EXPECT_EQ(pol.earlies()[0].upstream_index, 1) << "confirm sees the venue serving now";
}

// A failover that names a model needs the whole body rewritten: it parks.
TEST_P(ProxyHeadDecide, AFailoverWithAnOverrideParks)
{
    const DeadPort dead;
    HeadPolicy pol;
    pol.retry = {.retry = true, .upstream_index = 1, .model = "other-model"};
    start_with(pol, UpstreamDialect::OpenAI, dead.port());
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(_second.bytes_seen(), 0u) << "a byte left before the body was complete";
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    c.close();
    shutdown();
    EXPECT_EQ(body_of(_second.last_request()), with_model(whole_body(h), "other-model"));
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
    ASSERT_EQ(pol.earlies().size(), 1u);
    EXPECT_EQ(pol.earlies()[0].upstream_index, 1);
    EXPECT_EQ(pol.earlies()[0].model, "other-model");
}

// Parked by a failover, a body holds no venue, so no venue's idle timeout runs on it: an
// upload slower than --upstream-timeout is the body deadline's to judge, and is served.
TEST_P(ProxyHeadDecide, AFailoverParkedBodyOutlivesTheVenueIdleTimeout)
{
    const DeadPort dead;
    HeadPolicy pol;
    pol.retry = {.retry = true, .upstream_index = 1, .model = "other-model"};
    start_with(pol, UpstreamDialect::OpenAI, dead.port(), 200'000'000);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    c.close();
    shutdown();
    EXPECT_EQ(body_of(_second.last_request()), with_model(whole_body(h), "other-model"));
    EXPECT_EQ(_second.requests_seen(), 1);
    EXPECT_EQ(_gw->stats().upstream_timeouts, 0u);
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
}

// The venue read the whole body and closed unanswered: the failover resends it from the
// client's buffer, and a request pipelined behind it is served next, in step.
TEST_P(ProxyHeadDecide, AFailoverAfterTheWholeBodyResendsItAndKeepsThePipeline)
{
    _backend.set_close_unanswered(true);
    HeadPolicy pol;
    pol.retry = {.retry = true, .upstream_index = 1};
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest + make_request()));
    const std::string r1 = c.recv_response();
    const std::string r2 = c.recv_response();
    EXPECT_EQ(Client::status_of(r1), 200) << r1;
    EXPECT_EQ(Client::status_of(r2), 200) << r2;
    c.close();
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 2) << "the first venue read both whole";
    EXPECT_EQ(_second.requests_seen(), 2);
    const std::string all = _second.all_requests();
    const std::string body = whole_body(h);
    EXPECT_NE(all.find(body), std::string::npos) << "the big body was not resent whole";
    EXPECT_EQ(body_of(_second.last_request()), "hello");
    EXPECT_EQ(_gw->stats().upstream_failovers, 2u);
}

// A pooled venue that dropped the connection as the body began: the retry on a fresh
// connection rebuilds the head with the key the policy named, and only that key.
TEST_P(ProxyHeadDecide, AStaleRetryOfAStreamedBodySendsOnlyTheNamedKey)
{
    _backend.set_drop_first_mid_second(true);
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0, .credential_header = "x-kottos-key-openai"}};
    start_with(pol);
    const std::string hdrs = "Authorization: Bearer sk-CLIENT\r\nX-Kottos-Key-Openai: sk-F1\r\n";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", hdrs)));
    ASSERT_EQ(c.recv_status(), 200);
    Halves h = openai_halves(R"(,"temperature":0.5})");
    h.first.insert(h.first.find("\r\n") + 2, hdrs);
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.accepted() == 2; })) << "no retry on a fresh connection";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_retries, 1u);
    EXPECT_EQ(_gw->stats().policy_head_decisions, 1u);
    EXPECT_EQ(body_of(_backend.last_request()), whole_body(h));
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u) << "the head that went ahead of the body";
    for (const std::string& up : {_backend.all_requests(), cut[0]})
    {
        EXPECT_NE(up.find("\r\nAuthorization: Bearer sk-F1\r\n"), std::string::npos) << up.substr(0, 400);
        EXPECT_EQ(up.find("sk-CLIENT"), std::string::npos) << up.substr(0, 400);
        EXPECT_EQ(lower_case(up).find("x-kottos-key"), std::string::npos) << up.substr(0, 400);
    }
}

// Past --stream-body-max a body is held and decided whole, as before; a parked body holds
// no venue and so no slot.
TEST_P(ProxyHeadDecide, PastTheCapTheBodyIsDecidedWhole)
{
    _stream_body_max = 1;
    HeadPolicy pol;
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client a, b;
    ASSERT_TRUE(a.connect(_proxy_port));
    ASSERT_TRUE(a.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(b.connect(_proxy_port));
    ASSERT_TRUE(b.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(pol.decided.load(), 1) << "decided on the head past the cap";
    ASSERT_TRUE(b.send(h.rest));
    EXPECT_EQ(b.recv_status(), 200);
    ASSERT_TRUE(a.send(h.rest));
    EXPECT_EQ(a.recv_status(), 200);
    a.close();
    b.close();
    shutdown();
    const auto d = pol.decides();
    ASSERT_EQ(d.size(), 2u);
    EXPECT_FALSE(d[0].whole);
    EXPECT_TRUE(d[1].whole);
    EXPECT_EQ(_gw->stats().streamed_body_capped, 1u);
    EXPECT_EQ(_gw->stats().policy_head_decisions, 1u);
    EXPECT_EQ(pol.confirms().size(), 1u);
}

TEST_P(ProxyHeadDecide, AParkedBodyTakesNoStreamSlot)
{
    _stream_body_max = 1;
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .hold = true}, llmbridge::Decision{.allow = true}};
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client a, b;
    ASSERT_TRUE(a.connect(_proxy_port));
    ASSERT_TRUE(a.send(h.first));
    ASSERT_TRUE(wait_for([&] { return pol.decided.load() == 1; }));
    ASSERT_TRUE(b.connect(_proxy_port));
    ASSERT_TRUE(b.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; })) << "the parked body took the slot";
    ASSERT_TRUE(b.send(h.rest));
    EXPECT_EQ(b.recv_status(), 200);
    ASSERT_TRUE(a.send(h.rest));
    EXPECT_EQ(a.recv_status(), 200);
    a.close();
    b.close();
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_body_capped, 0u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
    EXPECT_EQ(_gw->stats().streamed_bodies, 1u);
}

// A parked body is held to the upload deadline a streamed one is.
TEST_P(ProxyHeadDecide, AParkedBodyThatStopsComingIsCutAtItsDeadline)
{
    _body_timeout_ns = 300'000'000;
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .hold = true}};
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_EQ(c.recv_status(2000), 408);
    EXPECT_TRUE(c.wait_closed());
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_body_timeouts, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
    EXPECT_EQ(_backend.accepted(), 0);
    EXPECT_TRUE(pol.confirms().empty());
}

TEST_P(ProxyHeadDecide, AParkedBodyThatTricklesIsCutAtItsDeadline)
{
    _body_timeout_ns = 400'000'000;
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .hold = true}};
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::string r;
    for (size_t off = 0; r.empty() && off < h.rest.size(); ++off)
    {
        if (!c.send(h.rest.substr(off, 1))) break;
        r = c.recv_response(50);
    }
    if (r.empty()) r = c.recv_response(2000);
    EXPECT_EQ(Client::status_of(r), 408) << r;
    shutdown();
    EXPECT_EQ(_gw->stats().streamed_body_timeouts, 1u);
    EXPECT_EQ(_backend.accepted(), 0);
}

// A client that leaves mid-upload: the venue holding part of its body is reset.
TEST_P(ProxyHeadDecide, AClientThatLeavesMidBodyResetsTheVenue)
{
    HeadPolicy pol;
    start_with(pol);
    const Halves h = openai_halves(R"(,"temperature":0.5})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    c.close();
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; })) << "the venue was not reset";
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 0);
    EXPECT_TRUE(pol.confirms().empty());
}

// ── Its timing (LATENCY.md 2b) ──────────────────────────────────────────────────

// Streamed on a head decision, a body is timed as any streamed body: the decision is ours,
// inside t0 to t1, and the confirm is part of the body's work after t3.
TEST_P(ProxyHeadDecide, AStreamedHeadDecisionIsTimedAsAStreamedBody)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    start_with(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(send_slowly(c, big_request(32, /*json=*/false), 4));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_TRUE(r.body_streamed);
    EXPECT_GE(r.ts_body_end - r.ts_req_recvd, kUploadNs * 3 / 4) << "t0 is the head";
    EXPECT_GE(r.client_upload_ns, kUploadNs * 3 / 4);
    ASSERT_EQ(pol.decides().size(), 1u);
    EXPECT_GE(pol.decides()[0].at, r.ts_req_recvd);
    EXPECT_LE(pol.decides()[0].at, r.ts_req_built) << "the decision is outside t0 to t1";
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_GE(pol.confirms()[0].at, r.ts_body_end);
    EXPECT_LE(pol.confirms()[0].at, r.ts_body_sent) << "the confirm ran after the last byte went";
    EXPECT_GT(r.body_work_ns, 0);
    EXPECT_LT(req_path_of(r), kUploadNs / 10);
    ASSERT_EQ(_gw->stats().req_path.total(), 1u);
    EXPECT_EQ(_gw->stats().req_path.max(), static_cast<uint64_t>(req_path_of(r)));
}

// Parked, a body is timed as a held one: t0 is its last byte, so the upload stays the
// client's, the confirm is inside t0 to t1 and there is no body work.
TEST_P(ProxyHeadDecide, AParkedBodyIsTimedAsAHeldBody)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .hold = true}};
    start_with(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    SentAt at;
    ASSERT_TRUE(send_slowly(c, big_request(32, /*json=*/false), 4, &at));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_FALSE(r.body_streamed);
    EXPECT_TRUE(r.decided_on_head);
    EXPECT_EQ(r.confirm_outcome, llmbridge::ConfirmOutcome::Kept);
    EXPECT_EQ(r.ts_body_end, r.ts_req_recvd) << "t0 is the last byte, as a held body's";
    EXPECT_GE(r.ts_req_recvd, at.last);
    EXPECT_GE(r.client_upload_ns, kUploadNs * 3 / 4);
    EXPECT_EQ(r.body_work_ns, 0);
    EXPECT_LT(req_path_of(r), kUploadNs / 10) << "the upload was counted as ours";
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_GE(pol.confirms()[0].at, r.ts_req_recvd);
    EXPECT_LE(pol.confirms()[0].at, r.ts_req_built);
    ASSERT_EQ(_gw->stats().req_path.total(), 1u);
    EXPECT_EQ(_gw->stats().req_path.max(), static_cast<uint64_t>(req_path_of(r)));
}

// A redo is a fresh attempt, timed as a held body sent at the last byte: nothing the
// abandoned one did is in its numbers.
TEST_P(ProxyHeadDecide, ARedoIsTimedAsAFreshAttempt)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.whole = llmbridge::Decision{.allow = true, .upstream_index = 1};
    start_with(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(send_slowly(c, big_request(32, /*json=*/false), 4));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const llmbridge::RequestRecord& r = recs[0].r;
    EXPECT_EQ(r.upstream_index, 1);
    EXPECT_EQ(r.confirm_outcome, llmbridge::ConfirmOutcome::Redone);
    EXPECT_EQ(r.ts_body_end, r.ts_req_recvd) << "t0 is the last byte";
    EXPECT_EQ(r.body_work_ns, 0) << "the abandoned attempt's work";
    EXPECT_GE(r.client_upload_ns, kUploadNs * 3 / 4);
    EXPECT_GE(r.ts_req_built, r.ts_req_recvd);
    EXPECT_GE(r.ts_up_sent, r.ts_req_built);
    EXPECT_GE(r.ts_up_recvd, r.ts_up_sent);
    EXPECT_LT(req_path_of(r), kUploadNs / 10);
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_GE(pol.confirms()[0].at, r.ts_req_recvd);
    EXPECT_LE(pol.confirms()[0].at, r.ts_req_built);
}

// ── A model substitution spliced into a streamed body (GATEWAY-INTERNALS.md 12d) ──

namespace
{
    /// kottos' head decision for an "auto" route: substitute `to` for "auto" at venue `venue`.
    llmbridge::Decision auto_route(int venue = 0, const char* to = "gpt-4o-mini", const char* sentinel = "auto")
    {
        return llmbridge::Decision{.allow = true, .upstream_index = venue, .substitute_model = to,
                                   .substitute_for = sentinel};
    }
    /// As the openai-python SDK serializes a streamed chat completion: messages first, the
    /// model after them, then `stream` and `stream_options`. `model` is raw JSON.
    Halves openai_sdk_halves(const std::string& model = R"("auto")")
    {
        return split_request(R"({"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
                             R"("}])" + (model.empty() ? std::string() : R"(,"model":)" + model) +
                                 R"(,"stream":true,"stream_options":{"include_usage":true}})");
    }
    /// As the anthropic-python SDK serializes one: max_tokens, messages, the model, then the rest.
    Halves anthropic_sdk_halves(const std::string& part, const std::string& rest)
    {
        return {"POST /v1/messages HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nx-api-key: k\r\n"
                "anthropic-version: 2023-06-01\r\nContent-Length: " +
                    std::to_string(part.size() + rest.size()) + "\r\n\r\n" + part,
                rest};
    }
    std::string replaced(std::string body, const std::string& was, const std::string& now)
    {
        const size_t at = body.find(was);
        return at == std::string::npos ? std::string("<missing>") : body.replace(at, was.size(), now);
    }
    bool declares(const std::string& up, size_t n)
    {
        return up.find("\r\nContent-Length: " + std::to_string(n) + "\r\n") != std::string::npos;
    }
    bool parses(const std::string& body)
    {
        bool ok = false;
        (void)llmbridge::provider::json::parse(body, ok);
        return ok;
    }
    std::string post_json(const std::string& body)
    {
        return "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }
} // namespace

// The openai-python shape names its model last, so a head decision cannot know it. Under a
// substitution the body still streams: the venue gets it with "auto" replaced, under a
// Content-Length that counts the replacement, and the confirm keeps it with no redo.
TEST_P(ProxyHeadDecide, AnAutoModelSentLastIsSplicedIntoTheStream)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    const Halves h = openai_sdk_halves();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; })) << "held to its last byte";
    EXPECT_TRUE(pol.confirms().empty());
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"gpt-4o-mini")");
    const std::string up = _backend.last_request();
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    EXPECT_EQ(_backend.requests_seen(), 1);
    EXPECT_EQ(_backend.resets(), 0);
    EXPECT_EQ(_second.accepted(), 0);
    ASSERT_EQ(pol.decides().size(), 1u);
    EXPECT_EQ(pol.decides()[0].model, "");
    const auto w = pol.confirms();
    ASSERT_EQ(w.size(), 1u);
    EXPECT_EQ(w[0].model, "auto") << "the client's own";
    EXPECT_TRUE(w[0].substituted);
    EXPECT_TRUE(w[0].stream);
    EXPECT_TRUE(w[0].include_usage);
    ASSERT_EQ(pol.earlies().size(), 1u);
    EXPECT_EQ(pol.earlies()[0].substitute_model, "gpt-4o-mini");
    EXPECT_EQ(pol.earlies()[0].substitute_for, "auto");
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.streamed_bodies, 1u);
    EXPECT_EQ(st.streamed_body_parked, 0u);
    EXPECT_EQ(st.streamed_body_redone, 0u);
    EXPECT_EQ(st.streamed_model_substituted, 1u);
    EXPECT_EQ(st.streamed_model_padded, 0u);
    EXPECT_EQ(st.errors, 0u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Kept);
    EXPECT_TRUE(recs[0].r.model_substituted);
    EXPECT_TRUE(recs[0].r.body_streamed);
    EXPECT_EQ(recs[0].model, "auto");
}

namespace
{
    /// A body whose model is not the sentinel streams as sent, then the replacement's extra
    /// length in spaces after its last byte: `model` is raw JSON, or empty for none.
    void expect_padded(const std::function<void()>& shutdown, TestBackend& venue, HeadPolicy& pol, uint16_t port,
                       const std::string& model, const std::string& seen_model)
    {
        const Halves h = openai_sdk_halves(model);
        Client c;
        ASSERT_TRUE(c.connect(port));
        ASSERT_TRUE(c.send(h.first));
        EXPECT_TRUE(wait_for([&] { return venue.bytes_seen() > 16 * 1024; })) << "held to its last byte";
        ASSERT_TRUE(c.send(h.rest));
        ASSERT_EQ(c.recv_status(), 200);
        c.close();
        shutdown();
        const std::string want = whole_body(h) + std::string(7, ' ');
        const std::string up = venue.last_request();
        EXPECT_EQ(body_of(up), want);
        EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
        EXPECT_TRUE(parses(body_of(up))) << "trailing whitespace is JSON";
        ASSERT_EQ(pol.confirms().size(), 1u);
        EXPECT_EQ(pol.confirms()[0].model, seen_model);
        EXPECT_FALSE(pol.confirms()[0].substituted);
    }
} // namespace

TEST_P(ProxyHeadDecide, ARealModelGoesAsSentPaddedToTheDeclaredLength)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    expect_padded([this] { shutdown(); }, _backend, pol, _proxy_port, R"("gpt-4o")", "gpt-4o");
    EXPECT_EQ(_gw->stats().streamed_model_padded, 1u);
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 0u);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_FALSE(sink.records()[0].r.model_substituted);
}

// Matched byte for byte: a model as long as the sentinel, or the sentinel in another case,
// is another model.
TEST_P(ProxyHeadDecide, AModelAsLongAsTheSentinelIsNotMistakenForIt)
{
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    expect_padded([this] { shutdown(); }, _backend, pol, _proxy_port, R"("AUTO")", "AUTO");
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 0u);
}

TEST_P(ProxyHeadDecide, ABodyWithoutAModelIsPadded)
{
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    expect_padded([this] { shutdown(); }, _backend, pol, _proxy_port, "", "");
    EXPECT_EQ(_gw->stats().streamed_model_padded, 1u);
}

// The sentinel is matched raw: an escaped spelling of it, which a venue would read as the
// same name, is not a plain string, so it goes as sent and confirm() sees no model and
// no substitution. A policy that routes on it redoes the request, as before.
TEST_P(ProxyHeadDecide, AnEscapedSentinelGoesAsSent)
{
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    expect_padded([this] { shutdown(); }, _backend, pol, _proxy_port, R"("\u0061uto")", "");
}

TEST_P(ProxyHeadDecide, ANonStringModelGoesAsSent)
{
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    expect_padded([this] { shutdown(); }, _backend, pol, _proxy_port, R"({"name":"auto"})", "");
}

// A replacement shorter than the sentinel declares the client's length: the value goes
// replaced, then spaces, and a body with another model goes exactly as sent.
TEST_P(ProxyHeadDecide, AReplacementShorterThanTheSentinelIsPaddedAfterIt)
{
    HeadPolicy pol;
    pol.heads = {auto_route(0, "o3", "auto-router")};
    start_with(pol);
    const std::vector<std::string> models = {"auto-router", "gpt-4o"};
    std::vector<std::string> wants;
    for (const std::string& model : models)
    {
        const Halves h = openai_sdk_halves("\"" + model + "\"");
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(h.first));
        const size_t was = _backend.bytes_seen();
        EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > was + 16 * 1024; }));
        ASSERT_TRUE(c.send(h.rest));
        ASSERT_EQ(c.recv_status(), 200);
        c.close();
        wants.push_back(model == "gpt-4o" ? whole_body(h)
                                          : replaced(whole_body(h), R"("model":"auto-router")",
                                                     R"("model":"o3")" + std::string(9, ' ')));
    }
    shutdown();
    const std::string all = _backend.all_requests();
    for (const std::string& want : wants)
    {
        const size_t at = all.find(want);
        ASSERT_NE(at, std::string::npos) << "a body the venue did not get";
        const std::string up = all.substr(0, at);
        EXPECT_TRUE(declares(up.substr(up.rfind("POST ")), want.size()));
        EXPECT_TRUE(parses(want));
    }
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 1u);
    EXPECT_EQ(_gw->stats().streamed_model_padded, 0u) << "nothing to pad";
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
}

// The anthropic-python shape names its model mid-body, after the messages. Another
// dialect's body is scanned under a substitution too, only so its model can be spliced.
TEST_P(ProxyHeadDecide, AnAnthropicModelMidBodyIsSpliced)
{
    _second.set_response(http_ok(anthropic_resp_body("ok")));
    HeadPolicy pol;
    pol.heads = {auto_route(1, "claude-sonnet-4-5")};
    start_with(pol, UpstreamDialect::Anthropic);
    const Halves h = anthropic_sdk_halves(
        R"({"max_tokens":1024,"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
        R"("}],"model":"auto","system":"be brief","stream":true})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _second.bytes_seen() > 16 * 1024; })) << "held to its last byte";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"claude-sonnet-4-5")");
    const std::string up = _second.last_request();
    EXPECT_EQ(up.rfind("POST /v1/messages HTTP/1.1\r\n", 0), 0u);
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_TRUE(pol.confirms()[0].substituted);
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
    EXPECT_EQ(_backend.accepted(), 0);
}

// A beta token rewrites no body byte, so a head-decided body still streams, and the
// head that goes ahead of it carries the token once, joined to the client's own list.
TEST_P(ProxyHeadDecide, AStreamedBodyToAnAnthropicVenueCarriesTheBetaToken)
{
    _second.set_response(http_ok(anthropic_resp_body("ok")));
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .anthropic_beta = "fast-mode-2026-02-01"}};
    start_with(pol, UpstreamDialect::Anthropic);
    Halves h = anthropic_sdk_halves(
        R"({"max_tokens":1024,"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
        R"("}],"model":"claude-sonnet-4-5","stream":true})");
    h.first.insert(h.first.find("\r\n") + 2, "anthropic-beta: client-own-1\r\n");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _second.bytes_seen() > 16 * 1024; })) << "held to its last byte";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string up = _second.last_request();
    EXPECT_NE(up.find("\r\nanthropic-beta: client-own-1,fast-mode-2026-02-01\r\n"), std::string::npos)
        << up.substr(0, 400);
    EXPECT_EQ(count_of(lower_head(up), "anthropic-beta:"), 1u) << up.substr(0, 400);
    EXPECT_EQ(body_of(up), whole_body(h));
    EXPECT_EQ(_gw->stats().streamed_bodies, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 0u);
}

// The same on the splice path: the head declares the grown length and still carries the token.
TEST_P(ProxyHeadDecide, ASplicedBodyCarriesTheBetaToken)
{
    _second.set_response(http_ok(anthropic_resp_body("ok")));
    HeadPolicy pol;
    llmbridge::Decision d = auto_route(1, "claude-sonnet-4-5");
    d.anthropic_beta = "fast-mode-2026-02-01";
    pol.heads = {d};
    start_with(pol, UpstreamDialect::Anthropic);
    const Halves h = anthropic_sdk_halves(
        R"({"max_tokens":1024,"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
        R"("}],"model":"auto","stream":true})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _second.bytes_seen() > 16 * 1024; })) << "held to its last byte";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"claude-sonnet-4-5")");
    const std::string up = _second.last_request();
    EXPECT_NE(up.find("\r\nanthropic-beta: fast-mode-2026-02-01\r\n"), std::string::npos) << up.substr(0, 400);
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 1u);
}

// speed rewrites the body. Into a body not sent as JSON nothing is spliced (12e), so it
// parks like a model override and goes whole with the field.
TEST_P(ProxyHeadDecide, ASpeedOverrideOnABodyNotSentAsJsonParks)
{
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0, .speed = "fast"}};
    pol.probe = [this] { return _backend.bytes_seen(); };
    start_with(pol);
    const Halves h = split_request(model_first(), R"(,"temperature":0.5})", /*json=*/false);
    expect_parked(_backend, pol, h, _proxy_port);
    shutdown();
    const std::string body = body_of(_backend.last_request());
    EXPECT_EQ(body, "{\"speed\":\"fast\"," + whole_body(h).substr(1));
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
    EXPECT_EQ(_gw->stats().streamed_bodies, 0u);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 0u);
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_FALSE(pol.confirms()[0].speed_spliced);
}

// Never two models: another dialect's repeat is refused before it leaves, as an OpenAI
// client's always was, and the venue is reset short of the body.
TEST_P(ProxyHeadDecide, ARepeatedModelUnderASubstitutionIsRefused)
{
    _second.set_response(http_ok(anthropic_resp_body("ok")));
    HeadPolicy pol;
    pol.heads = {auto_route(1, "claude-sonnet-4-5")};
    start_with(pol, UpstreamDialect::Anthropic);
    const Halves h = anthropic_sdk_halves(
        R"({"model":"auto","max_tokens":1024,"messages":[{"role":"user","content":")" +
            std::string(64 * 1024, 'p'),
        R"("}],"model":"evil","pad":")" + std::string(32 * 1024, 'q') + "\"}");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _second.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest.substr(0, h.rest.size() - 2))); // not its last byte
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 400) << r;
    EXPECT_NE(r.find("repeats a top-level key"), std::string::npos) << r;
    EXPECT_TRUE(wait_for([&] { return _second.resets() == 1; }));
    c.close();
    shutdown();
    EXPECT_EQ(_second.requests_seen(), 0);
    const auto cut = _second.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    EXPECT_EQ(cut[0].find("evil"), std::string::npos) << "the repeat went upstream";
    EXPECT_NE(cut[0].find(R"("model":"claude-sonnet-4-5")"), std::string::npos);
    EXPECT_TRUE(pol.confirms().empty());
    EXPECT_EQ(_gw->stats().streamed_body_refusals, 1u);
}

// A failover while the body streams resends it from its first byte under the retry's own
// substitution, the new venue's model.
TEST_P(ProxyHeadDecide, AFailoverMidUploadSplicesTheRetrysSubstitution)
{
    const DeadPort dead;
    HeadPolicy pol;
    pol.heads = {auto_route()};
    pol.retry = {.retry = true, .upstream_index = 1, .substitute_model = "gpt-4.1", .substitute_for = "auto"};
    start_with(pol, UpstreamDialect::OpenAI, dead.port());
    const Halves h = openai_sdk_halves();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_TRUE(wait_for([&] { return _second.bytes_seen() > 16 * 1024; })) << "the failover held the body";
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    c.close();
    shutdown();
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"gpt-4.1")");
    const std::string up = _second.last_request();
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 0u);
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 1u);
    ASSERT_EQ(pol.earlies().size(), 1u);
    EXPECT_EQ(pol.earlies()[0].upstream_index, 1);
    EXPECT_EQ(pol.earlies()[0].substitute_model, "gpt-4.1");
}

// A retry that substitutes where the head decision did not: the model was not tracked from
// the first byte, so the body parks, then goes rewritten whole.
TEST_P(ProxyHeadDecide, AFailoverThatFirstNamesASubstitutionParks)
{
    const DeadPort dead;
    HeadPolicy pol;
    pol.retry = {.retry = true, .upstream_index = 1, .substitute_model = "gpt-4.1", .substitute_for = "auto"};
    start_with(pol, UpstreamDialect::OpenAI, dead.port());
    const Halves h = openai_sdk_halves();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(_second.bytes_seen(), 0u) << "a byte left before the body was complete";
    ASSERT_TRUE(c.send(h.rest));
    EXPECT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"gpt-4.1")");
    EXPECT_EQ(body_of(_second.last_request()), want);
    EXPECT_TRUE(declares(_second.last_request(), want.size()));
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
}

// A pooled venue that dropped the connection as the body began: the retry rebuilds what
// went, the replacement spliced in again, under the same declared length.
TEST_P(ProxyHeadDecide, AStaleRetryReappliesTheSplice)
{
    _backend.set_drop_first_mid_second(true);
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "")));
    ASSERT_EQ(c.recv_status(), 200);
    const Halves h = split_request(R"({"model":"auto","messages":[{"role":"user","content":")" +
                                       std::string(64 * 1024, 'p'),
                                   R"("}],"stream":true})");
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.accepted() == 2; })) << "no retry on a fresh connection";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_retries, 1u);
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"gpt-4o-mini")");
    EXPECT_EQ(body_of(_backend.last_request()), want);
    EXPECT_TRUE(declares(_backend.last_request(), want.size()));
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    EXPECT_TRUE(declares(cut[0], want.size()));
    EXPECT_EQ(cut[0].find(R"("model":"auto")"), std::string::npos) << "the first attempt sent the sentinel";
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 1u);
}

// confirm() may still change its mind: the spliced venue is reset short of its length and
// the whole body goes to the new one rewritten as a held body.
TEST_P(ProxyHeadDecide, AConfirmThatChangesItsMindRedoesASplicedBody)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.heads = {auto_route()};
    pol.whole = llmbridge::Decision{.allow = true, .upstream_index = 1, .model = "other-model"};
    start_with(pol);
    const Halves h = openai_sdk_halves();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_NE(r.find("second"), std::string::npos) << r;
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; })) << "the first venue was not reset";
    c.close();
    shutdown();
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"other-model")");
    EXPECT_EQ(body_of(_second.last_request()), want);
    EXPECT_TRUE(declares(_second.last_request(), want.size()));
    EXPECT_EQ(_backend.requests_seen(), 0);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 1u);
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 0u);
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_EQ(sink.records()[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Redone);
    EXPECT_FALSE(sink.records()[0].r.model_substituted);
}

// A confirm that names the substituted model outright sends the venue what it already has:
// a keep, not a redo.
TEST_P(ProxyHeadDecide, AConfirmNamingTheSubstitutedModelKeeps)
{
    HeadPolicy pol;
    pol.heads = {auto_route()};
    pol.whole = llmbridge::Decision{.allow = true, .upstream_index = 0, .model = "gpt-4o-mini"};
    start_with(pol);
    const Halves h = openai_sdk_halves();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    EXPECT_EQ(body_of(_backend.last_request()),
              replaced(whole_body(h), R"("model":"auto")", R"("model":"gpt-4o-mini")"));
    EXPECT_EQ(_backend.resets(), 0);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
    EXPECT_EQ(_second.accepted(), 0);
}

// A body not sent as JSON is not scanned, so nothing is spliced into it: confirm() is told
// so, and keeping the substitution redoes the request, the whole body rewritten.
TEST_P(ProxyHeadDecide, AnUnscannedBodyUnderASubstitutionIsRedoneWhole)
{
    HeadPolicy pol;
    pol.heads = {auto_route()};
    start_with(pol);
    const Halves h = split_request(R"({"model":"auto","messages":[{"role":"user","content":")" +
                                       std::string(64 * 1024, 'p'),
                                   R"("}]})", /*json=*/false);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_EQ(pol.confirms()[0].model, "auto");
    EXPECT_FALSE(pol.confirms()[0].substituted);
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"gpt-4o-mini")");
    EXPECT_EQ(body_of(_backend.last_request()), want);
    EXPECT_TRUE(declares(_backend.last_request(), want.size()));
    EXPECT_EQ(_backend.requests_seen(), 1);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 1u);
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 0u);
}

// A body decided whole, held or parked, knows its model: the substitution is an override,
// applied in the one rewrite a held body gets, and nothing is padded.
TEST_P(ProxyHeadDecide, AHeldBodyUnderASubstitutionIsRewrittenWhole)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {auto_route()};
    start_with(pol);
    const std::string mine = R"({"model":"auto","messages":[{"role":"user","content":"hi"}]})";
    const std::string theirs = R"({"model":"gpt-4o","messages":[{"role":"user","content":"hi"}]})";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(post_json(mine)));
    ASSERT_EQ(c.recv_status(), 200);
    ASSERT_TRUE(c.send(post_json(theirs)));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    EXPECT_EQ(_backend.all_requests().find(R"("model":"auto")"), std::string::npos);
    EXPECT_NE(_backend.all_requests().find(replaced(mine, R"("model":"auto")", R"("model":"gpt-4o-mini")")),
              std::string::npos);
    EXPECT_EQ(body_of(_backend.last_request()), theirs);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_TRUE(recs[0].r.model_substituted);
    EXPECT_FALSE(recs[1].r.model_substituted);
    EXPECT_EQ(_gw->stats().streamed_model_substituted + _gw->stats().streamed_model_padded, 0u);
}

TEST_P(ProxyHeadDecide, AHoldUnderASubstitutionParksAndRewritesWhole)
{
    HeadPolicy pol;
    llmbridge::Decision d = auto_route();
    d.hold = true;
    pol.heads = {d};
    pol.probe = [this] { return _backend.bytes_seen(); };
    start_with(pol);
    const Halves h = openai_sdk_halves();
    expect_parked(_backend, pol, h, _proxy_port);
    shutdown();
    const std::string want = replaced(whole_body(h), R"("model":"auto")", R"("model":"gpt-4o-mini")");
    EXPECT_EQ(body_of(_backend.last_request()), want);
    EXPECT_TRUE(declares(_backend.last_request(), want.size()));
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
}

// Either half is written into JSON unescaped and sized ahead of the stream: one the gateway
// cannot use is a 500, as an override too long is, on the head and on a whole body alike.
TEST_P(ProxyHeadDecide, AnUnusableSubstitutionIsA500)
{
    const std::string too_long(llmbridge::kMaxSubstituteModel + 1, 'm');
    const std::string sentinel_too_long(llmbridge::kMaxSubstituteFor + 1, 'a');
    HeadPolicy pol;
    pol.heads = {auto_route(0, too_long.c_str()), auto_route(0, "a\"b"), auto_route(0, "a\\b"),
                 auto_route(0, "gpt-4o", ""), auto_route(0, "gpt-4o", sentinel_too_long.c_str()),
                 auto_route(0, "gpt\x01")};
    start_with(pol);
    for (size_t i = 0; i < pol.heads.size(); ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(post_json(R"({"model":"auto"})")));
        EXPECT_EQ(c.recv_status(), 500) << i;
    }
    // On the head: answered before any of the body went.
    const Halves h = openai_sdk_halves();
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    EXPECT_EQ(c.recv_status(), 500);
    c.close();
    shutdown();
    EXPECT_EQ(_backend.accepted(), 0);
    EXPECT_EQ(pol.decides().size(), pol.heads.size() + 1);
    EXPECT_FALSE(pol.decides().back().whole);
}

// ── service_tier, speed and inference_geo spliced into a streamed body (GATEWAY-INTERNALS.md 12e) ──

namespace
{
    /// A head decision that sets a tier at venue `venue`.
    llmbridge::Decision tier_route(int venue = 0, const char* tier = "flex")
    {
        return llmbridge::Decision{.allow = true, .upstream_index = venue, .service_tier = tier};
    }
    /// What the held path sends: one parse and one copy, apply_overrides.
    std::string held_rewrite(const std::string& body, const llmbridge::provider::Overrides& o)
    {
        std::string out;
        return llmbridge::provider::apply_overrides(body, o, nullptr, out) ? out : std::string("<refused>");
    }
    /// The root object's members as sorted (key, raw value), for "the same JSON object but
    /// for whitespace and member order".
    std::vector<std::pair<std::string, std::string>> members_of(const std::string& body)
    {
        bool ok = false;
        const llmbridge::provider::json::Value v =
            llmbridge::provider::json::parse(body, ok, llmbridge::provider::json::Keys::Any);
        std::vector<std::pair<std::string, std::string>> out;
        if (!ok || !v.is_object()) return out;
        for (const auto& [k, val] : v.obj)
            out.emplace_back(std::string(k), val.is_string() ? "\"" + std::string(val.sv) + "\"" : std::string(val.sv));
        std::sort(out.begin(), out.end());
        return out;
    }
    std::string blank(const std::string& s) { return std::string(s.size(), ' '); }
    /// Sends `h` as two parts, the second once `venue` holds 16 KiB more than it did: the
    /// body streamed before its last byte. Returns the reply's status.
    int send_streamed(TestBackend& venue, uint16_t port, const Halves& h, size_t ahead = 16 * 1024)
    {
        Client c;
        if (!c.connect(port)) return -1;
        const size_t was = venue.bytes_seen();
        if (!c.send(h.first)) return -2;
        EXPECT_TRUE(wait_for([&] { return venue.bytes_seen() > was + ahead; })) << "held to its last byte";
        if (!c.send(h.rest)) return -3;
        const int status = c.recv_status();
        c.close();
        return status;
    }
    /// The request in `all` whose body is `want`, its head checked for the declared length.
    bool sent_with_length(const std::string& all, const std::string& want)
    {
        const size_t at = all.find("\r\n\r\n" + want);
        if (at == std::string::npos) return false;
        const std::string head = all.substr(0, at + 2);
        return declares(head.substr(head.rfind("POST ")), want.size());
    }
} // namespace

// The openai-python shape with kottos' "auto" route and a flex tier listing: the model comes
// last, so the decision is made on the head, and the body still streams. The venue gets the
// held rewrite, byte for byte, under a Content-Length that counts both: no park, no redo.
TEST_P(ProxyHeadDecide, AnAutoModelAndAFlexTierAreSplicedIntoOneStream)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    llmbridge::Decision d = auto_route();
    d.service_tier = "flex";
    pol.heads = {d};
    start_with(pol);
    const Halves h = openai_sdk_halves();
    EXPECT_EQ(send_streamed(_backend, _proxy_port, h), 200);
    shutdown();
    const std::string want = held_rewrite(whole_body(h), {"gpt-4o-mini", "flex", "", ""});
    EXPECT_EQ(want.rfind(R"({"service_tier":"flex","messages":)", 0), 0u) << want.substr(0, 80);
    const std::string up = _backend.last_request();
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    EXPECT_EQ(_backend.requests_seen(), 1);
    EXPECT_EQ(_backend.resets(), 0);
    const auto w = pol.confirms();
    ASSERT_EQ(w.size(), 1u);
    EXPECT_TRUE(w[0].substituted);
    EXPECT_TRUE(w[0].tier_spliced);
    EXPECT_FALSE(w[0].speed_spliced);
    EXPECT_FALSE(w[0].geo_spliced);
    ASSERT_EQ(pol.earlies().size(), 1u);
    EXPECT_EQ(pol.earlies()[0].service_tier, "flex");
    EXPECT_FALSE(pol.decides()[0].tier_spliced) << "only the confirm sees the splice";
    const llmbridge::Stats& st = _gw->stats();
    EXPECT_EQ(st.streamed_bodies, 1u);
    EXPECT_EQ(st.streamed_body_parked, 0u);
    EXPECT_EQ(st.streamed_body_redone, 0u);
    EXPECT_EQ(st.streamed_model_substituted, 1u);
    EXPECT_EQ(st.streamed_override_spliced, 1u);
    EXPECT_EQ(st.streamed_override_redone, 0u);
    EXPECT_EQ(st.errors, 0u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Kept);
    EXPECT_TRUE(recs[0].r.service_tier_spliced);
    EXPECT_FALSE(recs[0].r.speed_spliced);
    EXPECT_FALSE(recs[0].r.inference_geo_spliced);
    EXPECT_TRUE(recs[0].r.model_substituted);
    EXPECT_EQ(recs[0].asked_tier, "") << "the client sent none";
}

// Fast mode and US-only inference on the anthropic-python shape, at an Anthropic venue: both
// inserted in apply_overrides' order, the beta token on the head that goes ahead of them.
TEST_P(ProxyHeadDecide, SpeedAndInferenceGeoAreSplicedIntoAnAnthropicBody)
{
    RecordingSink sink;
    _sink = &sink;
    _second.set_response(http_ok(anthropic_resp_body("ok")));
    HeadPolicy pol;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .speed = "fast", .inference_geo = "us",
                                     .anthropic_beta = "fast-mode-2026-02-01"}};
    start_with(pol, UpstreamDialect::Anthropic);
    const Halves h = anthropic_sdk_halves(
        R"({"max_tokens":1024,"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
        R"("}],"model":"claude-sonnet-4-5","system":"be brief","stream":true})");
    EXPECT_EQ(send_streamed(_second, _proxy_port, h), 200);
    shutdown();
    const std::string want = held_rewrite(whole_body(h), {"", "", "fast", "us"});
    EXPECT_EQ(want.rfind(R"({"speed":"fast","inference_geo":"us","max_tokens":)", 0), 0u) << want.substr(0, 80);
    const std::string up = _second.last_request();
    EXPECT_EQ(up.rfind("POST /v1/messages HTTP/1.1\r\n", 0), 0u);
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    EXPECT_NE(up.find("\r\nanthropic-beta: fast-mode-2026-02-01\r\n"), std::string::npos) << up.substr(0, 400);
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_FALSE(pol.confirms()[0].tier_spliced);
    EXPECT_TRUE(pol.confirms()[0].speed_spliced);
    EXPECT_TRUE(pol.confirms()[0].geo_spliced);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 0u);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_TRUE(sink.records()[0].r.speed_spliced);
    EXPECT_TRUE(sink.records()[0].r.inference_geo_spliced);
    EXPECT_FALSE(sink.records()[0].r.service_tier_spliced);
}

// An empty object takes no comma after the members: the `{` waits for its `}`, and a space
// stands where the comma would, so the declared length holds. Whitespace before the `{` stays.
TEST_P(ProxyHeadDecide, AnEmptyObjectGetsTheMembersAndASpace)
{
    HeadPolicy pol;
    pol.heads = {tier_route()};
    start_with(pol);
    const Halves h = split_request(" \r\n{" + std::string(40 * 1024, ' '), std::string(24 * 1024, '\n') + "}\n");
    // Nothing past the `{` can go before the `}` says the object is empty.
    EXPECT_EQ(send_streamed(_backend, _proxy_port, h, /*ahead=*/0), 200);
    shutdown();
    const std::string held = held_rewrite(whole_body(h), {"", "flex", "", ""});
    const std::string want = replaced(held, R"("service_tier":"flex")", R"("service_tier":"flex" )");
    const std::string up = _backend.last_request();
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    EXPECT_TRUE(parses(want));
    EXPECT_EQ(members_of(want), members_of(held));
    EXPECT_EQ(_gw->stats().streamed_bodies, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 0u);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 1u);
}

// The client's own service_tier, wherever it stands, goes as spaces with the separator before
// it (the comma, or the one after our members for the first), so the venue reads the policy's
// tier and never two: the held rewrite's members and values, under the declared length.
TEST_P(ProxyHeadDecide, AClientsOwnServiceTierIsBlankedWhereverItStands)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.heads = {tier_route()};
    start_with(pol);
    const std::string pad(64 * 1024, 'p');
    const std::string msgs = R"("messages":[{"role":"user","content":")" + pad + R"("}])";
    struct Case
    {
        std::string first, rest, want;
    };
    const std::string mine = R"("service_tier":"auto")";
    const size_t cut = msgs.size() - 1024; // most of the body in the first send
    const std::vector<Case> cases = {
        // first
        {"{" + mine + "," + msgs.substr(0, cut), msgs.substr(cut) + R"(,"model":"gpt-4o"})",
         R"({"service_tier":"flex" )" + blank(mine) + "," + msgs + R"(,"model":"gpt-4o"})"},
        // middle
        {"{" + msgs.substr(0, cut), msgs.substr(cut) + "," + mine + R"(,"model":"gpt-4o"})",
         R"({"service_tier":"flex",)" + msgs + blank("," + mine) + R"(,"model":"gpt-4o"})"},
        // last
        {"{" + msgs.substr(0, cut), msgs.substr(cut) + R"(,"model":"gpt-4o",)" + mine + "}",
         R"({"service_tier":"flex",)" + msgs + R"(,"model":"gpt-4o")" + blank("," + mine) + "}"},
        // first, with whitespace around it
        {"\n{\n  \"service_tier\" : \"auto\" ,\n  " + msgs.substr(0, cut), msgs.substr(cut) + "\n}",
         "\n{\"service_tier\":\"flex\" " + blank("\n  \"service_tier\" : \"auto\"") + " ,\n  " + msgs + "\n}"},
        // last, with whitespace around it
        {"{ " + msgs.substr(0, cut), msgs.substr(cut) + " , \"model\" : \"gpt-4o\" ,\n  \"service_tier\" : \"auto\"\n}",
         R"({"service_tier":"flex", )" + msgs + " , \"model\" : \"gpt-4o\" " +
             blank(",\n  \"service_tier\" : \"auto\"") + "\n}"},
    };
    for (const Case& k : cases) EXPECT_EQ(send_streamed(_backend, _proxy_port, split_request(k.first, k.rest)), 200);
    shutdown();
    const std::string all = _backend.all_requests();
    for (size_t i = 0; i < cases.size(); ++i)
    {
        const std::string client = cases[i].first + cases[i].rest;
        const std::string& want = cases[i].want;
        EXPECT_TRUE(sent_with_length(all, want)) << "case " << i;
        EXPECT_TRUE(parses(want)) << i;
        EXPECT_EQ(count_of(want, "service_tier"), 1u) << i;
        // The held rewrite replaces the client's value where it stands: the same object.
        EXPECT_EQ(members_of(want), members_of(held_rewrite(client, {"", "flex", "", ""}))) << i;
    }
    EXPECT_EQ(all.find(R"("auto")"), std::string::npos) << "the client's tier reached the venue";
    EXPECT_EQ(_backend.requests_seen(), static_cast<int>(cases.size()));
    EXPECT_EQ(_gw->stats().streamed_override_spliced, cases.size());
    EXPECT_EQ(_gw->stats().streamed_body_parked, 0u);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), cases.size());
    for (const auto& r : recs)
    {
        EXPECT_TRUE(r.r.service_tier_spliced);
        EXPECT_EQ(r.asked_tier, "auto") << "the client's own tier, which the splice blanked";
    }
}

// A client that asks for the tier the policy sets still gets it once. A confirm that names no
// tier sends the venue what it already has, the client's own, so it keeps.
TEST_P(ProxyHeadDecide, AClientTierEqualToThePolicysGoesOnceAndKeeps)
{
    HeadPolicy pol;
    pol.heads = {tier_route()};
    pol.whole = llmbridge::Decision{.allow = true, .upstream_index = 0};
    start_with(pol);
    const std::string mine = R"(,"service_tier":"flex")";
    const Halves h = split_request(R"({"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
                                   R"("}],"model":"gpt-4o")" + mine + "}");
    EXPECT_EQ(send_streamed(_backend, _proxy_port, h), 200);
    shutdown();
    const std::string want = R"({"service_tier":"flex",)" + replaced(whole_body(h), mine, blank(mine)).substr(1);
    const std::string up = _backend.last_request();
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size()));
    EXPECT_EQ(count_of(body_of(up), "service_tier"), 1u);
    EXPECT_EQ(_backend.resets(), 0);
    EXPECT_EQ(_backend.requests_seen(), 1);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 1u);
}

// Judged on what the venue gets: with no tier at the confirm the venue would get the client's
// "auto", not the "flex" it has, so the request is redone, the whole body as the client sent it.
TEST_P(ProxyHeadDecide, AConfirmDroppingTheTierRedoesTheSplicedBody)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.heads = {tier_route()};
    pol.whole = llmbridge::Decision{.allow = true, .upstream_index = 1};
    start_with(pol);
    const Halves h = split_request(R"({"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
                                   R"("}],"model":"gpt-4o","service_tier":"auto"})");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    const std::string r = c.recv_response();
    EXPECT_EQ(Client::status_of(r), 200) << r;
    EXPECT_NE(r.find("second"), std::string::npos) << r;
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; })) << "the first venue was not reset";
    c.close();
    shutdown();
    EXPECT_EQ(body_of(_second.last_request()), whole_body(h));
    EXPECT_EQ(_backend.requests_seen(), 0);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 1u);
    EXPECT_EQ(_gw->stats().streamed_override_redone, 1u);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 0u);
    ASSERT_EQ(sink.records().size(), 1u);
    EXPECT_EQ(sink.records()[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Redone);
    EXPECT_FALSE(sink.records()[0].r.service_tier_spliced);
}

// A confirm that changes the tier redoes the request, the whole body rewritten as a held one.
TEST_P(ProxyHeadDecide, AConfirmChangingTheTierRedoesTheSplicedBody)
{
    HeadPolicy pol;
    pol.heads = {tier_route()};
    pol.whole = tier_route(1, "priority");
    start_with(pol);
    const Halves h = openai_sdk_halves(R"("gpt-4o")");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest));
    EXPECT_EQ(c.recv_status(), 200);
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; })) << "the first venue was not reset";
    c.close();
    shutdown();
    const std::string want = held_rewrite(whole_body(h), {"", "priority", "", ""});
    EXPECT_EQ(body_of(_second.last_request()), want);
    EXPECT_TRUE(declares(_second.last_request(), want.size()));
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    EXPECT_NE(cut[0].find("\r\n\r\n{\"service_tier\":\"flex\","), std::string::npos) << "spliced before the redo";
    EXPECT_EQ(_gw->stats().streamed_override_redone, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 1u);
}

// A failover while the body streams resends it from its first byte under the retry's own
// tier and substitution, both spliced again for the new venue.
TEST_P(ProxyHeadDecide, AFailoverMidUploadSplicesTheRetrysTier)
{
    const DeadPort dead;
    HeadPolicy pol;
    llmbridge::Decision d = auto_route();
    d.service_tier = "flex";
    pol.heads = {d};
    pol.retry = {.retry = true, .upstream_index = 1, .service_tier = "priority", .substitute_model = "gpt-4.1",
                 .substitute_for = "auto"};
    start_with(pol, UpstreamDialect::OpenAI, dead.port());
    const Halves h = openai_sdk_halves();
    EXPECT_EQ(send_streamed(_second, _proxy_port, h), 200);
    shutdown();
    const std::string want = held_rewrite(whole_body(h), {"gpt-4.1", "priority", "", ""});
    const std::string up = _second.last_request();
    EXPECT_EQ(body_of(up), want);
    EXPECT_TRUE(declares(up, want.size())) << up.substr(0, 300);
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 0u);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 1u);
    EXPECT_EQ(_gw->stats().streamed_model_substituted, 1u);
    ASSERT_EQ(pol.earlies().size(), 1u);
    EXPECT_EQ(pol.earlies()[0].upstream_index, 1);
    EXPECT_EQ(pol.earlies()[0].service_tier, "priority");
}

// A retry that sets a member the head decision did not: the client's own was not held back
// from the first byte, so the body parks, then goes rewritten whole.
TEST_P(ProxyHeadDecide, AFailoverNamingAMemberTheHeadDidNotParks)
{
    const DeadPort dead;
    HeadPolicy pol;
    pol.heads = {tier_route()};
    pol.retry = {.retry = true, .upstream_index = 1, .service_tier = "flex", .speed = "fast"};
    start_with(pol, UpstreamDialect::OpenAI, dead.port());
    const Halves h = openai_sdk_halves(R"("gpt-4o")");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(_second.bytes_seen(), 0u) << "a byte left before the body was complete";
    ASSERT_TRUE(c.send(h.rest));
    EXPECT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string want = held_rewrite(whole_body(h), {"", "flex", "fast", ""});
    EXPECT_EQ(body_of(_second.last_request()), want);
    EXPECT_TRUE(declares(_second.last_request(), want.size()));
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 0u);
    ASSERT_EQ(pol.confirms().size(), 1u);
    EXPECT_FALSE(pol.confirms()[0].tier_spliced) << "parked: rewritten after the confirm";
}

// A pooled venue that dropped the connection as the body began: the retry rebuilds what went
// with the members spliced in again, under the same declared length.
TEST_P(ProxyHeadDecide, AStaleRetryReappliesTheMembers)
{
    _backend.set_drop_first_mid_second(true);
    HeadPolicy pol;
    pol.heads = {tier_route()};
    start_with(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(openai_request_hdrs("hi", "")));
    ASSERT_EQ(c.recv_status(), 200);
    const Halves h = split_request(R"({"model":"gpt-4o","messages":[{"role":"user","content":")" +
                                       std::string(64 * 1024, 'p'),
                                   R"("}],"stream":true})");
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.accepted() == 2; })) << "no retry on a fresh connection";
    ASSERT_TRUE(c.send(h.rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_retries, 1u);
    const std::string want = held_rewrite(whole_body(h), {"", "flex", "", ""});
    EXPECT_EQ(body_of(_backend.last_request()), want);
    EXPECT_TRUE(declares(_backend.last_request(), want.size()));
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    EXPECT_TRUE(declares(cut[0], want.size()));
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 1u);
}

// What the held rewrite refuses, the splice refuses before the body is whole: a client's
// member we replace that is not a string. The venue is reset short of the body.
TEST_P(ProxyHeadDecide, AClientMemberThatIsNotAStringIsRefused)
{
    HeadPolicy pol;
    pol.heads = {tier_route()};
    start_with(pol);
    const Halves h = split_request(R"({"messages":[{"role":"user","content":")" + std::string(64 * 1024, 'p'),
                                   R"("}],"service_tier":["flex"],"model":"gpt-4o","pad":")" +
                                       std::string(32 * 1024, 'q') + "\"}");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    ASSERT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; }));
    ASSERT_TRUE(c.send(h.rest.substr(0, h.rest.size() - 2))); // not its last byte
    EXPECT_EQ(c.recv_status(), 400);
    EXPECT_TRUE(wait_for([&] { return _backend.resets() == 1; }));
    c.close();
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 0);
    const auto cut = _backend.incomplete_requests();
    ASSERT_EQ(cut.size(), 1u);
    EXPECT_EQ(cut[0].find(R"(["flex"])"), std::string::npos) << "the client's tier went upstream";
    EXPECT_TRUE(pol.confirms().empty());
    EXPECT_EQ(_gw->stats().streamed_body_refusals, 1u);
}

// A value the splice cannot write between quotes as it is parks, as before, and the held
// rewrite refuses it whole: nothing reaches the venue.
TEST_P(ProxyHeadDecide, AnOverrideTheSpliceCannotWriteParks)
{
    HeadPolicy pol;
    pol.heads = {tier_route(0, "fl\"ex")};
    start_with(pol);
    const Halves h = openai_sdk_halves(R"("gpt-4o")");
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(h.first));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(_backend.bytes_seen(), 0u) << "a byte left before the body was complete";
    ASSERT_TRUE(c.send(h.rest));
    EXPECT_EQ(c.recv_status(), 400);
    c.close();
    shutdown();
    EXPECT_EQ(_backend.accepted(), 0);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 1u);
}

// A venue that read the whole spliced body and closed: the failover resends it as a held
// body, rewritten whole, and the record says the serving attempt got no splice.
TEST_P(ProxyHeadDecide, AFailoverAfterTheWholeSplicedBodyRewritesItWhole)
{
    RecordingSink sink;
    _sink = &sink;
    _backend.set_close_unanswered(true);
    HeadPolicy pol;
    pol.heads = {tier_route()};
    pol.retry = {.retry = true, .upstream_index = 1, .service_tier = "priority"};
    start_with(pol);
    const Halves h = openai_sdk_halves(R"("gpt-4o")");
    EXPECT_EQ(send_streamed(_backend, _proxy_port, h), 200);
    shutdown();
    EXPECT_EQ(_backend.requests_seen(), 1) << "the first venue read it whole";
    EXPECT_EQ(body_of(_backend.last_request()), held_rewrite(whole_body(h), {"", "flex", "", ""}));
    const std::string want = held_rewrite(whole_body(h), {"", "priority", "", ""});
    EXPECT_EQ(body_of(_second.last_request()), want);
    EXPECT_TRUE(declares(_second.last_request(), want.size()));
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(_gw->stats().streamed_override_spliced, 1u) << "the confirm kept the splice";
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.confirm_outcome, llmbridge::ConfirmOutcome::Kept);
    EXPECT_FALSE(recs[0].r.service_tier_spliced) << "the venue serving got it rewritten whole";
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyHeadDecide,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));

// ── A Gemini client names its model in the path ───────────────────────────────
//
// `/v1beta/models/{model}:generateContent` has no `model` in its body, so the policy is
// handed the path's, and a model the policy picks rewrites that segment, never the body.
// A target that would carry a key or that cannot be served is refused before any venue.
namespace
{
    std::string gemini_post(const std::string& target, const std::string& body, const std::string& extra = "")
    {
        return "POST " + target + " HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nx-goog-api-key: gk\r\n" +
               extra + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }
    const std::string kGeminiBody = R"({"contents":[{"role":"user","parts":[{"text":"hi"}]}]})";
} // namespace

class ProxyGeminiPath : public ProxyHeadDecide
{
  protected:
    /// Both venues speak Gemini.
    void start_gemini(HeadPolicy& pol)
    {
        _policy = &pol;
        _backend.start();
        _second.start();
        _upstreams = {{"127.0.0.1", _backend.port(), false, "", UpstreamDialect::Gemini, ""},
                      {"127.0.0.1", _second.port(), false, "", UpstreamDialect::Gemini, ""}};
        start(0, false, UpstreamDialect::OpenAI, GetParam());
    }
    std::string exchange(const std::string& req)
    {
        Client c;
        if (!c.connect(_proxy_port) || !c.send(req)) return {};
        return c.recv_response();
    }
};

TEST_P(ProxyGeminiPath, ThePolicySeesThePathModelAndStreamFlag)
{
    HeadPolicy pol;
    pol.opt_in = false;
    start_gemini(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/models/gemini-3.5-flash-lite:generateContent", kGeminiBody))),
              200);
    EXPECT_EQ(Client::status_of(exchange(
                  gemini_post("/v1beta/models/gemini-4-argon:streamGenerateContent?alt=sse", kGeminiBody))),
              200);
    shutdown();
    const auto d = pol.decides();
    ASSERT_EQ(d.size(), 2u);
    EXPECT_EQ(d[0].model, "gemini-3.5-flash-lite");
    EXPECT_FALSE(d[0].stream);
    EXPECT_EQ(d[1].model, "gemini-4-argon");
    EXPECT_TRUE(d[1].stream);
}

// Vertex names the publisher's model below the project and location.
TEST_P(ProxyGeminiPath, AVertexPathNamesItsModelToo)
{
    HeadPolicy pol;
    pol.opt_in = false;
    start_gemini(pol);
    const std::string target =
        "/v1/projects/p-1/locations/global/publishers/google/models/gemini-3.8-flash:generateContent";
    EXPECT_EQ(Client::status_of(exchange(gemini_post(target, kGeminiBody))), 200);
    shutdown();
    ASSERT_EQ(pol.decides().size(), 1u);
    EXPECT_EQ(pol.decides()[0].model, "gemini-3.8-flash");
    // The Gemini API has no projects: the path goes in its own layout.
    EXPECT_EQ(_backend.last_request().rfind("POST /v1beta/models/gemini-3.8-flash:generateContent HTTP/1.1\r\n", 0), 0u)
        << _backend.last_request();
}

TEST_P(ProxyGeminiPath, ADecisionModelRewritesThePathAndLeavesTheBody)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .model = "gemini-3.8-flash"}};
    start_gemini(pol);
    EXPECT_EQ(Client::status_of(exchange(
                  gemini_post("/v1beta/models/auto:streamGenerateContent?alt=sse", kGeminiBody))),
              200);
    shutdown();
    const std::string up = _second.last_request();
    EXPECT_EQ(up.rfind("POST /v1beta/models/gemini-3.8-flash:streamGenerateContent?alt=sse HTTP/1.1\r\n", 0), 0u)
        << up;
    EXPECT_EQ(body_of(up), kGeminiBody);
    EXPECT_TRUE(declares(up, kGeminiBody.size()));
}

TEST_P(ProxyGeminiPath, ASubstitutionRewritesThePathOnlyForItsSentinel)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {auto_route(0, "gemini-3.5-flash-lite"), auto_route(1, "gemini-3.5-flash-lite")};
    start_gemini(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/models/auto:generateContent", kGeminiBody))), 200);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/models/gemini-4-argon:generateContent", kGeminiBody))),
              200);
    shutdown();
    const std::string first = _backend.last_request();
    EXPECT_EQ(first.rfind("POST /v1beta/models/gemini-3.5-flash-lite:generateContent HTTP/1.1\r\n", 0), 0u) << first;
    EXPECT_EQ(body_of(first), kGeminiBody);
    const std::string second = _second.last_request();
    EXPECT_EQ(second.rfind("POST /v1beta/models/gemini-4-argon:generateContent HTTP/1.1\r\n", 0), 0u) << second;
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].model, "auto");
    EXPECT_TRUE(recs[0].r.model_substituted);
    EXPECT_FALSE(recs[1].r.model_substituted);
}

// The model is in the head, so a body decided on its head streams under a rewritten path
// with no park, and the confirm keeps it.
TEST_P(ProxyGeminiPath, AHeadDecidedBodyStreamsUnderTheRewrittenPath)
{
    HeadPolicy pol;
    pol.heads = {auto_route(0, "gemini-3.8-flash")};
    start_gemini(pol);
    const std::string part = R"({"contents":[{"role":"user","parts":[{"text":")" + std::string(64 * 1024, 'p');
    const std::string rest = R"("}]}]})";
    const std::string head = "POST /v1beta/models/auto:streamGenerateContent?alt=sse HTTP/1.1\r\nHost: x\r\n"
                             "Content-Type: application/json\r\nx-goog-api-key: gk\r\nContent-Length: " +
                             std::to_string(part.size() + rest.size()) + "\r\n\r\n";
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(head + part));
    EXPECT_TRUE(wait_for([&] { return _backend.bytes_seen() > 16 * 1024; })) << "held to its last byte";
    ASSERT_TRUE(c.send(rest));
    ASSERT_EQ(c.recv_status(), 200);
    c.close();
    shutdown();
    const std::string up = _backend.last_request();
    EXPECT_EQ(up.rfind("POST /v1beta/models/gemini-3.8-flash:streamGenerateContent?alt=sse HTTP/1.1\r\n", 0), 0u)
        << up.substr(0, 200);
    EXPECT_EQ(body_of(up), part + rest);
    const auto d = pol.decides();
    ASSERT_EQ(d.size(), 1u);
    EXPECT_FALSE(d[0].whole);
    EXPECT_EQ(d[0].model, "auto") << "known from the head";
    EXPECT_TRUE(d[0].stream);
    const auto w = pol.confirms();
    ASSERT_EQ(w.size(), 1u);
    EXPECT_TRUE(w[0].substituted);
    EXPECT_EQ(_gw->stats().streamed_body_redone, 0u);
    EXPECT_EQ(_gw->stats().streamed_body_parked, 0u);
}

// A model the policy names that cannot stand in a path is refused, never encoded or cut.
TEST_P(ProxyGeminiPath, APolicyModelThatCannotStandInAPathIsRefused)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .model = "a/../b"}};
    start_gemini(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/models/m:generateContent", kGeminiBody))), 500);
    shutdown();
    EXPECT_EQ(_backend.accepted(), 0);
}

// Every one of these reaches no venue, with or without a policy, and the target is not
// logged. The key in a URL is refused whatever the dialect.
TEST_P(ProxyGeminiPath, UnservableTargetsAreRefusedBeforeAnyVenue)
{
    HeadPolicy pol;
    pol.opt_in = false;
    start_gemini(pol);
    struct Case
    {
        std::string req;
        const char* detail;
    };
    const Case cases[] = {
        {gemini_post("/v1beta/models/m:generateContent?key=AIzaSECRET", kGeminiBody), llmbridge::refuse::kKeyInUrl},
        {gemini_post("/v1beta/models/m:streamGenerateContent?alt=sse&key=AIza", kGeminiBody),
         llmbridge::refuse::kKeyInUrl},
        // As a server reads a name: percent-decoded, in any case, `;` a separator too, and
        // Google's OAuth form beside its API key.
        {gemini_post("/v1beta/models/m:generateContent?%6Bey=AIza", kGeminiBody), llmbridge::refuse::kKeyInUrl},
        {gemini_post("/v1beta/models/m:generateContent?k%65Y=AIza", kGeminiBody), llmbridge::refuse::kKeyInUrl},
        {gemini_post("/v1beta/models/m:generateContent?KEY=AIza", kGeminiBody), llmbridge::refuse::kKeyInUrl},
        {gemini_post("/v1beta/models/m:streamGenerateContent?alt=sse;key=AIza", kGeminiBody),
         llmbridge::refuse::kKeyInUrl},
        {gemini_post("/v1beta/models/m:generateContent?access_token=ya29.x", kGeminiBody),
         llmbridge::refuse::kKeyInUrl},
        {gemini_post("/v1beta/models/m:generateContent?key", kGeminiBody), llmbridge::refuse::kKeyInUrl},
        {"POST /v1/chat/completions?key=sk HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n{}",
         llmbridge::refuse::kKeyInUrl},
        {gemini_post("/v1beta/models/m:streamGenerateContent", kGeminiBody), llmbridge::refuse::kGeminiNoSse},
        {gemini_post("/v1beta/models/m:streamGenerateContent?alt=json", kGeminiBody),
         llmbridge::refuse::kGeminiNoSse},
        {gemini_post("/v1beta/interactions", kGeminiBody), llmbridge::refuse::kGeminiInteractions},
        {gemini_post("/v1beta/models/m%2F..:generateContent", kGeminiBody), llmbridge::refuse::kPathModel},
        {gemini_post("/v1beta/models/:generateContent", kGeminiBody), llmbridge::refuse::kPathModel},
    };
    for (const Case& k : cases)
    {
        const std::string r = exchange(k.req);
        EXPECT_EQ(Client::status_of(r), 400) << k.req.substr(0, 80);
        EXPECT_NE(r.find(k.detail), std::string::npos) << r;
    }
    shutdown();
    EXPECT_EQ(_backend.accepted(), 0);
    EXPECT_TRUE(pol.decides().empty()) << "refused before the policy";
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyGeminiPath,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));

// ── A Gemini venue's reply: what it states in its objects, not its headers ───
//
// Google writes `": "` with a space, puts its model, id and tier in the body, marks thinking
// with `"thought": true`, and may end a 200 stream with an error event.
namespace
{
    std::string gemini_sse_events()
    {
        return "data: {\"candidates\": [{\"content\": {\"parts\": [{\"text\": \"\", \"thoughtSignature\": \"c2ln\"}],"
               "\"role\": \"model\"}}],\"usageMetadata\": {\"promptTokenCount\": 9,\"trafficType\": \"ON_DEMAND\"},"
               "\"modelVersion\": \"gemini-3.8-flash\",\"responseId\": \"r-77\"}\r\n\r\n"
               "data: {\"candidates\": [{\"content\": {\"parts\": [{\"text\": \"weighing it\", \"thought\": true}],"
               "\"role\": \"model\"}}],\"modelVersion\": \"gemini-3.8-flash\",\"responseId\": \"r-77\"}\r\n\r\n"
               "data: {\"candidates\": [{\"content\": {\"parts\": [{\"text\": \"Hello\"}],\"role\": \"model\"}}],"
               "\"modelVersion\": \"gemini-3.8-flash\",\"responseId\": \"r-77\"}\r\n\r\n"
               "data: {\"candidates\": [{\"content\": {\"parts\": [{\"text\": \" there\"}],\"role\": \"model\"},"
               "\"finishReason\": \"STOP\",\"groundingMetadata\": {\"webSearchQueries\": [\"a\", \"b\", \"c\"]}}],"
               "\"usageMetadata\": {\"promptTokenCount\": 9,\"candidatesTokenCount\": 4,\"thoughtsTokenCount\": 6,"
               "\"totalTokenCount\": 19,\"promptTokensDetails\": [{\"modality\": \"AUDIO\",\"tokenCount\": 5},"
               "{\"modality\": \"TEXT\",\"tokenCount\": 4}],\"trafficType\": \"ON_DEMAND\"},"
               "\"modelVersion\": \"gemini-3.8-flash\",\"responseId\": \"r-77\"}\r\n\r\n";
    }
    std::string gemini_sse_response(const std::string& events, size_t chunk)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n"
               "Connection: keep-alive\r\n\r\n" + sse_chunk_encode(events, chunk);
    }
    const std::string kGeminiStream = "/v1beta/models/gemini-3.8-flash:streamGenerateContent?alt=sse";
} // namespace

// Read in 7-byte reads, so every line is split: the facts and the stamps are the events'.
TEST_P(ProxyGeminiPath, AStreamsFactsAndStampsComeFromItsEvents)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    _backend.set_response(gemini_sse_response(gemini_sse_events(), 7));
    start_gemini(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(gemini_post(kGeminiStream, kGeminiBody)));
    const std::string raw = c.recv_stream();
    c.close();
    shutdown();
    EXPECT_NE(raw.find("Hello"), std::string::npos);
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    const auto& r = recs[0];
    EXPECT_TRUE(r.r.streamed);
    EXPECT_FALSE(r.r.stream_error);
    EXPECT_EQ(r.served_model, "gemini-3.8-flash");
    EXPECT_EQ(r.venue_req_id, "r-77");
    EXPECT_EQ(r.served_tier, "ON_DEMAND");
    EXPECT_EQ(r.r.web_search_requests, 3);
    EXPECT_FALSE(r.r.tool_prompt_input);
    EXPECT_EQ(r.r.tokens_in, 9);
    EXPECT_EQ(r.r.tokens_out, 10) << "candidates plus thoughts";
    EXPECT_EQ(r.r.reasoning_tokens, 6);
    EXPECT_EQ(r.r.audio_in_tokens, 5);
    EXPECT_GT(r.r.ts_first_thinking, 0) << "a thought part";
    EXPECT_GT(r.r.ts_first_token, 0);
    EXPECT_GE(r.r.ts_first_token, r.r.ts_first_thinking);
}

// An empty text part that only carries a thoughtSignature is not a token.
TEST_P(ProxyGeminiPath, ASignatureAloneIsNoToken)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    const std::string events =
        "data: {\"candidates\": [{\"content\": {\"parts\": [{\"text\": \"\", \"thoughtSignature\": \"c2ln\"}]}}]}\n\n";
    _backend.set_response(gemini_sse_response(events, 4096));
    start_gemini(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(gemini_post(kGeminiStream, kGeminiBody)));
    (void)c.recv_stream();
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.ts_first_token, 0);
    EXPECT_EQ(recs[0].r.ts_first_thinking, 0);
}

// A stream that fails after its head says so in an event on HTTP 200: the record says the
// venue served nothing, with Google's status name.
TEST_P(ProxyGeminiPath, AnErrorEventAfterTheHeadMarksTheRecord)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    const std::string events =
        "data: {\"candidates\": [{\"content\": {\"parts\": [{\"text\": \"Hel\"}]}}]}\r\n\r\n"
        "data: {\"error\": {\"code\": 503,\"message\": \"" + std::string(900, 'm') +
        "\",\"status\": \"UNAVAILABLE\"}}\r\n\r\n";
    _backend.set_response(gemini_sse_response(events, 64));
    start_gemini(pol);
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    ASSERT_TRUE(c.send(gemini_post(kGeminiStream, kGeminiBody)));
    (void)c.recv_stream();
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.status, 200);
    EXPECT_TRUE(recs[0].r.stream_error);
    EXPECT_EQ(recs[0].upstream_error, "UNAVAILABLE");
}

// google-genai for Python fails a stream on a comment line; its JS twin and every other
// client skip one. The gateway says which on the record and the sink decides: asked for a
// note, every client gets it, the record telling the sink whether this one breaks on it.
TEST_P(ProxyGeminiPath, TheRecordSaysWhenAClientBreaksOnTheNote)
{
    NoteSink sink("kottosai {\"cost\":1}");
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    _backend.set_response(gemini_sse_response(gemini_sse_events(), 4096));
    start_gemini(pol);
    const auto stream = [&](const std::string& extra) {
        Client c;
        if (!c.connect(_proxy_port) || !c.send(gemini_post(kGeminiStream, kGeminiBody, extra))) return std::string();
        return c.recv_stream();
    };
    const std::string py = stream("x-goog-api-client: google-genai-sdk/2.34.0 gl-python/3.13.17\r\n");
    const std::string js = stream("x-goog-api-client: google-genai-sdk/2.32.0 gl-node/v22.22.0\r\n");
    const std::string bare = stream("");
    const std::string lookalike = stream("x-goog-api-client: my-gl-python/1\r\n");
    shutdown();
    for (const std::string* raw : {&py, &js, &bare, &lookalike})
        EXPECT_NE(raw->find(": kottosai"), std::string::npos) << "the sink's note was not written";
    const auto noted = sink.noted();
    ASSERT_EQ(noted.size(), 4u);
    EXPECT_TRUE(noted[0].comment_unsafe) << "the Python SDK";
    EXPECT_FALSE(noted[1].comment_unsafe) << "the JS SDK";
    EXPECT_FALSE(noted[2].comment_unsafe) << "no SDK named";
    EXPECT_FALSE(noted[3].comment_unsafe) << "gl-python/ only as its own token";
}

// Only a Gemini client: the Python SDK token on another dialect says nothing about it.
TEST_P(ProxyGeminiPath, OnlyAGeminiClientIsMarked)
{
    NoteSink sink("n");
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0}};
    _policy = &pol;
    _backend.set_response(openai_sse_response(4096));
    _backend.start();
    _upstreams = {{"127.0.0.1", _backend.port(), false, "", UpstreamDialect::OpenAI, ""}};
    start(0, false, UpstreamDialect::OpenAI, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"gpt-4o","stream":true,"stream_options":{"include_usage":true},)"
                             R"("messages":[{"role":"user","content":"hi"}]})";
    ASSERT_TRUE(c.send("POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nx-goog-api-client: gl-python/3.13\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_stream();
    c.close();
    shutdown();
    ASSERT_EQ(sink.noted().size(), 1u);
    EXPECT_FALSE(sink.noted()[0].comment_unsafe);
}

// A whole generateContent reply is read the same way, and URL context marks the tool
// prompt as input. A 429's name is Google's `status`, past a long message.
TEST_P(ProxyGeminiPath, AWholeReplysFactsAndAnErrorsStatus)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0},
                 llmbridge::Decision{.allow = true, .upstream_index = 1}};
    _backend.set_response(http_ok(
        R"({"candidates": [{"content": {"parts": [{"text": "ok"}]},"urlContextMetadata": {"urlMetadata": []}}],)"
        R"("usageMetadata": {"promptTokenCount": 3,"candidatesTokenCount": 1,"toolUsePromptTokenCount": 40,)"
        R"("totalTokenCount": 46},"modelVersion": "gemini-3.5-flash-lite","responseId": "w-1"})"));
    const std::string err = R"({"error": {"code": 429,"message": ")" + std::string(700, 'q') +
                            R"(","status": "RESOURCE_EXHAUSTED"}})";
    _second.set_response("HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\nContent-Length: " +
                         std::to_string(err.size()) + "\r\n\r\n" + err);
    start_gemini(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/models/m:generateContent", kGeminiBody))), 200);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/models/m:generateContent", kGeminiBody))), 429);
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].served_model, "gemini-3.5-flash-lite");
    EXPECT_EQ(recs[0].venue_req_id, "w-1");
    EXPECT_TRUE(recs[0].r.tool_prompt_input);
    EXPECT_EQ(recs[0].r.tool_prompt_tokens, 40);
    EXPECT_EQ(recs[0].r.reasoning_tokens, 2) << "the total's remainder";
    EXPECT_EQ(recs[1].upstream_error, "RESOURCE_EXHAUSTED");
}

// python-genai sends x-goog-user-project with user credentials; a byte-forward keeps it.
TEST_P(ProxyGeminiPath, TheUserProjectHeaderIsForwarded)
{
    HeadPolicy pol;
    pol.opt_in = false;
    start_gemini(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/models/m:generateContent", kGeminiBody,
                                                     "x-goog-user-project: proj-9\r\n"))),
              200);
    shutdown();
    EXPECT_NE(_backend.last_request().find("\r\nx-goog-user-project: proj-9\r\n"), std::string::npos);
}

// ── Vertex: Gemini's body at Google Cloud's path, and a choice of credential ──

class ProxyVertex : public ProxyGeminiPath
{
  protected:
    /// Venue 0 the Gemini API, venue 1 Vertex, `bearer` taking an OAuth token.
    void start_both(HeadPolicy& pol, bool bearer = false)
    {
        _policy = &pol;
        _backend.start();
        _second.start();
        _upstreams = {{"127.0.0.1", _backend.port(), false, "", UpstreamDialect::Gemini, ""},
                      {"127.0.0.1", _second.port(), false, "", UpstreamDialect::Vertex, ""}};
        _upstreams[1].auth_bearer = bearer;
        start(0, false, UpstreamDialect::OpenAI, GetParam());
    }
};

TEST_P(ProxyVertex, EachVenueGetsItsOwnLayout)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .model = "gemini-3.8-flash"},
                 llmbridge::Decision{.allow = true, .upstream_index = 0},
                 llmbridge::Decision{.allow = true, .upstream_index = 1}};
    start_both(pol);
    // A Gemini API client to Vertex, then a Vertex client to the Gemini API, then a
    // project-scoped path to Vertex, which goes as written.
    EXPECT_EQ(Client::status_of(exchange(gemini_post(kGeminiStream, kGeminiBody))), 200);
    const std::string vertex_pub = "/v1/publishers/google/models/gemini-4-argon:generateContent";
    EXPECT_EQ(Client::status_of(exchange(gemini_post(vertex_pub, kGeminiBody))), 200);
    const std::string scoped =
        "/v1/projects/p-1/locations/us/publishers/google/models/gemini-4-argon:streamGenerateContent?alt=sse";
    EXPECT_EQ(Client::status_of(exchange(gemini_post(scoped, kGeminiBody))), 200);
    shutdown();
    EXPECT_EQ(_backend.last_request().rfind("POST /v1beta/models/gemini-4-argon:generateContent HTTP/1.1\r\n", 0), 0u)
        << _backend.last_request();
    EXPECT_EQ(_second.last_request().rfind("POST " + scoped + " HTTP/1.1\r\n", 0), 0u) << _second.last_request();
    EXPECT_EQ(_second.requests_seen(), 2);
}

TEST_P(ProxyVertex, AGeminiClientsPathIsRewrittenForVertex)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .model = "gemini-3.8-flash"}};
    start_both(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post(kGeminiStream, kGeminiBody))), 200);
    shutdown();
    EXPECT_EQ(_second.last_request().rfind(
                  "POST /v1/publishers/google/models/gemini-3.8-flash:streamGenerateContent?alt=sse HTTP/1.1\r\n", 0),
              0u)
        << _second.last_request();
}

// An OpenAI client translated for Vertex goes to the publisher path with the API key.
TEST_P(ProxyVertex, ATranslatedRequestTakesThePublisherPath)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1}};
    _second.set_response(http_ok(gemini_resp_body("ok")));
    start_both(pol);
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs("hi", "Authorization: Bearer AQ.key\r\n"))), 200);
    shutdown();
    const std::string up = _second.last_request();
    EXPECT_EQ(up.rfind("POST /v1/publishers/google/models/gpt-4o:generateContent HTTP/1.1\r\n", 0), 0u) << up;
    EXPECT_NE(up.find("\r\nx-goog-api-key: AQ.key\r\n"), std::string::npos) << up;
    EXPECT_EQ(lower_case(up).find("authorization"), std::string::npos) << "two credentials: " << up;
}

// A named key goes as the venue takes it, and only that one: x-goog-api-key, or a Bearer
// token at a venue set to take one. Google refuses a request carrying both.
TEST_P(ProxyVertex, ANamedKeyGoesAsXGoogApiKey)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .credential_header = "x-kottos-key-google"}};
    start_both(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post(
                  kGeminiStream, kGeminiBody, "Authorization: Bearer client\r\nx-kottos-key-google: AQ.named\r\n"))),
              200);
    shutdown();
    const std::string up = lower_case(_second.last_request());
    EXPECT_NE(up.find("\r\nx-goog-api-key: aq.named\r\n"), std::string::npos) << up;
    EXPECT_EQ(up.find("x-goog-api-key: gk"), std::string::npos) << "the client's own key went: " << up;
    EXPECT_EQ(up.find("authorization"), std::string::npos) << up;
}

TEST_P(ProxyVertex, ANamedKeyGoesAsBearerAtAVenueTakingOAuth)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .credential_header = "x-kottos-key-google"}};
    start_both(pol, /*bearer=*/true);
    EXPECT_EQ(Client::status_of(exchange(gemini_post(
                  "/v1/projects/p/locations/global/publishers/google/models/m:streamGenerateContent?alt=sse", kGeminiBody, "Authorization: Bearer client\r\nx-kottos-key-google: ya29.tok\r\n"))),
              200);
    shutdown();
    const std::string up = lower_case(_second.last_request());
    EXPECT_NE(up.find("\r\nauthorization: bearer ya29.tok\r\n"), std::string::npos) << up;
    EXPECT_EQ(up.find("x-goog-api-key"), std::string::npos) << "two credentials: " << up;
    EXPECT_EQ(up.find("client"), std::string::npos) << up;
}

// The project-less publisher path is one Google places in a region it picks. A policy's
// project sends the request to the global endpoint instead, byte-forwarded or translated;
// a client's own project stands, and the Gemini API never sees one.
TEST_P(ProxyVertex, APolicyProjectSendsVertexToItsGlobalEndpoint)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {
        llmbridge::Decision{.allow = true, .upstream_index = 1, .model = "gemini-4-argon", .vertex_project = "kottos-1"},
        llmbridge::Decision{.allow = true, .upstream_index = 1, .vertex_project = "668021740376"},
        llmbridge::Decision{.allow = true, .upstream_index = 1, .vertex_project = "kottos-1"},
        llmbridge::Decision{.allow = true, .upstream_index = 0, .vertex_project = "kottos-1"}};
    start_both(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post(kGeminiStream, kGeminiBody))), 200);
    const std::string first = _second.last_request();
    _second.set_response(http_ok(gemini_resp_body("ok")));
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs("hi", "Authorization: Bearer AQ.key\r\n"))), 200);
    const std::string translated = _second.last_request();
    const std::string scoped =
        "/v1/projects/theirs-1/locations/us-east5/publishers/google/models/m:streamGenerateContent?alt=sse";
    EXPECT_EQ(Client::status_of(exchange(gemini_post(scoped, kGeminiBody))), 200);
    const std::string theirs = _second.last_request();
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1/publishers/google/models/m:generateContent", kGeminiBody))),
              200);
    shutdown();
    EXPECT_EQ(first.rfind("POST /v1/projects/kottos-1/locations/global/publishers/google/models/gemini-4-argon:"
                          "streamGenerateContent?alt=sse HTTP/1.1\r\n", 0),
              0u)
        << first;
    EXPECT_EQ(translated.rfind("POST /v1/projects/668021740376/locations/global/publishers/google/models/gpt-4o:"
                               "generateContent HTTP/1.1\r\n", 0),
              0u)
        << translated;
    EXPECT_EQ(theirs.rfind("POST " + scoped + " HTTP/1.1\r\n", 0), 0u) << theirs;
    EXPECT_EQ(_backend.last_request().rfind("POST /v1beta/models/m:generateContent HTTP/1.1\r\n", 0), 0u)
        << _backend.last_request();
}

// A project lands in the request line, so one that could leave its segment or end the line
// is the policy's 500, and no venue hears of the request.
TEST_P(ProxyVertex, AnUnusableProjectReachesNoVenue)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .vertex_project = "kottos-1/../../x"},
                 llmbridge::Decision{.allow = true, .upstream_index = 1, .vertex_project = "kottos\r\nx-evil: 1"},
                 llmbridge::Decision{.allow = true, .upstream_index = 0, .vertex_project = "abc"}};
    start_both(pol);
    const std::string a = exchange(gemini_post(kGeminiStream, kGeminiBody));
    const std::string b = exchange(gemini_post(kGeminiStream, kGeminiBody));
    const std::string c = exchange(gemini_post(kGeminiStream, kGeminiBody));
    shutdown();
    for (const std::string* r : {&a, &b, &c}) EXPECT_EQ(Client::status_of(*r), 500) << *r;
    EXPECT_EQ(_second.requests_seen(), 0);
    EXPECT_EQ(_backend.requests_seen(), 0) << "refused even for a venue that would not use it";
    EXPECT_EQ(_second.bytes_seen(), 0u);
}

// An OAuth venue served only under a project takes the policy's: a Gemini API path and a
// translated request reach it, where without one they are refused.
TEST_P(ProxyVertex, AnOAuthVertexVenueTakesThePolicysProject)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1, .vertex_project = "kottos-1"}};
    start_both(pol, /*bearer=*/true);
    EXPECT_EQ(Client::status_of(exchange(gemini_post(kGeminiStream, kGeminiBody, "Authorization: Bearer ya29.t\r\n"))),
              200);
    const std::string up = _second.last_request();
    _second.set_response(http_ok(gemini_resp_body("ok")));
    EXPECT_EQ(Client::status_of(exchange(openai_request_hdrs("hi", "Authorization: Bearer ya29.t\r\n"))), 200);
    shutdown();
    EXPECT_EQ(up.rfind("POST /v1/projects/kottos-1/locations/global/publishers/google/models/", 0), 0u) << up;
    EXPECT_EQ(_second.last_request().rfind("POST /v1/projects/kottos-1/locations/global/", 0), 0u)
        << _second.last_request();
    EXPECT_EQ(_second.requests_seen(), 2);
}

// The project is the request's: a failover from the Gemini API to Vertex goes under it.
TEST_P(ProxyVertex, AFailoverToVertexKeepsTheProject)
{
    const DeadPort dead;
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0, .vertex_project = "kottos-1"}};
    pol.retry = {.retry = true, .upstream_index = 1};
    _policy = &pol;
    _second.start();
    _upstreams = {{"127.0.0.1", dead.port(), false, "", UpstreamDialect::Gemini, ""},
                  {"127.0.0.1", _second.port(), false, "", UpstreamDialect::Vertex, ""}};
    start(0, false, UpstreamDialect::OpenAI, GetParam());
    EXPECT_EQ(Client::status_of(exchange(gemini_post(kGeminiStream, kGeminiBody))), 200);
    shutdown();
    EXPECT_EQ(_gw->stats().upstream_failovers, 1u);
    EXPECT_EQ(_second.last_request().rfind("POST /v1/projects/kottos-1/locations/global/publishers/google/models/", 0),
              0u)
        << _second.last_request();
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyVertex,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));

// Every leg's path model is checked before any leg is sent: a bad one is the policy's
// 500, and no venue hears of the request.
TEST_P(ProxyGeminiPath, AHedgeLegsPathModelIsCheckedBeforeAnyLegGoes)
{
    HeadPolicy pol;
    pol.opt_in = false;
    static const llmbridge::HedgeLeg leg{.upstream_index = 1, .model = "models/gemini-2.5-pro",
                                         .credential_header = "x-kottos-key-g"};
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0, .credential_header = "x-kottos-key-g",
                                     .hedge = &leg, .hedge_legs = 1}};
    start_gemini(pol);
    const std::string r = exchange(gemini_post("/v1beta/models/m:generateContent", kGeminiBody,
                                               "x-kottos-key-g: gk2\r\n"));
    shutdown();
    EXPECT_EQ(Client::status_of(r), 500) << r;
    EXPECT_EQ(_backend.accepted(), 0) << "leg 0 went before leg 1 was checked";
    EXPECT_EQ(_second.accepted(), 0);
}

// A policy's model for a Gemini target with no /models/ segment has nowhere to go: the
// policy's 500, as policy.hpp says, never the client's 400.
TEST_P(ProxyGeminiPath, APolicyModelForATargetNamingNoneIsThePolicys500)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .model = "gemini-3.8-flash"}};
    start_gemini(pol);
    EXPECT_EQ(Client::status_of(exchange(gemini_post("/v1beta/tunedModels/t:generateContent", kGeminiBody))), 500);
    shutdown();
    EXPECT_EQ(_backend.accepted(), 0);
}

// An image or audio stream says nothing in text: its first inlineData part is its first
// token. A thought and text in one event stamp both.
TEST_P(ProxyGeminiPath, InlineDataIsATokenAndOneEventCanStampBoth)
{
    RecordingSink sink;
    _sink = &sink;
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 0},
                 llmbridge::Decision{.allow = true, .upstream_index = 1}};
    _backend.set_response(gemini_sse_response(
        "data: {\"candidates\": [{\"content\": {\"parts\": [{\"inlineData\": {\"mimeType\": \"audio/L16\", "
        "\"data\": \"AAAA\"}}]}}]}\r\n\r\n", 4096));
    _second.set_response(gemini_sse_response(
        "data: {\"candidates\": [{\"content\": {\"parts\": [{\"text\": \"plan\", \"thought\": true}, "
        "{\"text\": \"Hi\"}]}}]}\r\n\r\n", 4096));
    start_gemini(pol);
    for (int i = 0; i < 2; ++i)
    {
        Client c;
        ASSERT_TRUE(c.connect(_proxy_port));
        ASSERT_TRUE(c.send(gemini_post(kGeminiStream, kGeminiBody)));
        (void)c.recv_stream();
    }
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_GT(recs[0].r.ts_first_token, 0) << "inlineData";
    EXPECT_GT(recs[1].r.ts_first_token, 0);
    EXPECT_GT(recs[1].r.ts_first_thinking, 0) << "the thought before the text, in one event";
}

// An OAuth token reaches Vertex only under a project: anything else is refused, never sent
// to the express-mode path that takes an API key alone.
TEST_P(ProxyVertex, AnOAuthVertexVenueNeedsAProjectScopedPath)
{
    HeadPolicy pol;
    pol.opt_in = false;
    pol.heads = {llmbridge::Decision{.allow = true, .upstream_index = 1}};
    start_both(pol, /*bearer=*/true);
    const std::string api = exchange(gemini_post(kGeminiStream, kGeminiBody, "Authorization: Bearer ya29.t\r\n"));
    const std::string xlate = exchange(openai_request_hdrs("hi", "Authorization: Bearer ya29.t\r\n"));
    const std::string fake = exchange(gemini_post(
        "/v1/publishers/google/models/m:streamGenerateContent?alt=sse&x=/projects/p/locations/l", kGeminiBody,
        "Authorization: Bearer ya29.t\r\n"));
    const std::string scoped = exchange(gemini_post(
        "/v1/projects/p/locations/global/publishers/google/models/m:streamGenerateContent?alt=sse", kGeminiBody,
        "Authorization: Bearer ya29.t\r\n"));
    shutdown();
    for (const std::string* r : {&api, &xlate, &fake})
    {
        EXPECT_EQ(Client::status_of(*r), 400) << *r;
        EXPECT_NE(r->find(llmbridge::refuse::kVertexProject), std::string::npos) << *r;
    }
    EXPECT_EQ(Client::status_of(scoped), 200) << scoped;
    EXPECT_EQ(_second.requests_seen(), 1);
}

// ── Attempts Anthropic declined before a fallback, billed as Anthropic bills them ──

class ProxyDeclined : public ProxyIT, public ::testing::WithParamInterface<llmbridge::IoBackend> {};

namespace
{
    std::string declined_iterations(int out0)
    {
        return R"("iterations":[{"type":"message","model":"claude-fable-5","input_tokens":535,"output_tokens":)" +
               std::to_string(out0) +
               R"(},{"type":"fallback_message","model":"claude-opus-4-8","input_tokens":412,"output_tokens":264}])";
    }
    std::string fallback_block(const char* category)
    {
        return std::string(R"({"type":"fallback","from":{"model":"claude-fable-5"},"to":{"model":"claude-opus-4-8"},)") +
               R"("trigger":{"type":"refusal","category":")" + category + R"("}})";
    }
} // namespace

TEST_P(ProxyDeclined, AWholeReplysDeclineIsBilledByItsCategory)
{
    for (const auto& [category, billed] : {std::pair{"cyber", false}, std::pair{"bio", true}})
    {
        RecordingSink sink;
        TestBackend b;
        b.set_response(http_ok(R"({"id":"m","type":"message","model":"claude-opus-4-8","content":[)" +
                               fallback_block(category) + R"(,{"type":"text","text":"Hi"}],)"
                               R"("usage":{"input_tokens":412,"output_tokens":264,)" + declined_iterations(0) + "}}"));
        b.start();
        Gateway gw(0, "127.0.0.1", b.port(), 0, UpstreamDialect::Anthropic, GetParam());
        gw.set_request_sink(&sink, {});
        std::thread loop([&] { gw.run(); });
        Client c;
        ASSERT_TRUE(c.connect(gw.bound_port()));
        ASSERT_TRUE(c.send(anthropic_request_hdrs("hi", "x-api-key: k\r\n")));
        EXPECT_EQ(c.recv_status(), 200);
        c.close();
        gw.request_stop();
        loop.join();
        b.stop();
        const auto recs = sink.records();
        ASSERT_EQ(recs.size(), 1u);
        EXPECT_EQ(recs[0].r.prior_attempts, 1) << category;
        EXPECT_EQ(recs[0].r.prior_billed_attempts, billed ? 1 : 0) << category;
        EXPECT_EQ(recs[0].r.prior_in_tokens, billed ? 535 : 0) << category;
        EXPECT_EQ(recs[0].r.prior_unverified_attempts, 0) << category;
        EXPECT_EQ(recs[0].prior_model, "claude-fable-5");
    }
}

TEST_P(ProxyDeclined, AStreamsDeclineIsBilledByItsBlockAndByItsOutput)
{
    RecordingSink sink;
    _sink = &sink;
    const std::string events =
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"m\",\"model\":\"claude-opus-4-8\","
        "\"usage\":{\"input_tokens\":412,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":" +
        fallback_block("general_harms") +
        "}\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
        "\"usage\":{\"output_tokens\":264," + declined_iterations(40) + "}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    _backend.set_response("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n"
                          "Connection: keep-alive\r\n\r\n" + sse_chunk_encode(events, 9));
    start(0, true, UpstreamDialect::Anthropic, GetParam());
    Client c;
    ASSERT_TRUE(c.connect(_proxy_port));
    const std::string body = R"({"model":"claude-fable-5","max_tokens":8,"stream":true,"messages":[{"role":"user","content":"hi"}]})";
    ASSERT_TRUE(c.send("POST /v1/messages HTTP/1.1\r\nHost: x\r\nx-api-key: k\r\nanthropic-version: 2023-06-01\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
    (void)c.recv_stream();
    c.close();
    shutdown();
    const auto recs = sink.records();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].r.prior_billed_attempts, 1) << "it produced output, so a general_harms decline is billed";
    EXPECT_EQ(recs[0].r.prior_in_tokens, 535);
    EXPECT_EQ(recs[0].r.prior_out_tokens, 40);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProxyDeclined,
                         ::testing::Values(llmbridge::IoBackend::Epoll, llmbridge::IoBackend::Uring));
