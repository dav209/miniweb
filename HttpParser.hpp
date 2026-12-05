#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>

// ===== HTTP/1.1 请求（解析结果）=====
struct HttpRequest {
    std::string method;    // GET / POST
    std::string target;    // 原始请求目标（含 query）
    std::string path;      // target 去掉 query 的部分，路由用
    std::string version;   // HTTP/1.1 / HTTP/1.0
    std::string body;      // 请求体（当前只支持 Content-Length 模式）
    std::size_t content_length = 0;
    bool has_content_length = false;
    bool keep_alive = true;   // HTTP/1.1 默认 true；Connection: close 覆盖
};

// ===== HTTP 请求解析状态机（增量式）=====
// 为什么不用一次性 strstr("\r\n\r\n")：
//   1) TCP 是字节流：一个请求可能分多个包到（半包），多个请求也可能挤在一个包里（粘包）；
//   2) 一次性查找要么反复扫描整个缓冲（O(n^2)），要么只能在"刚好读全"时才能处理；
//   3) 状态机按字节推进：已解析的字节不再回看，吃多少算多少，不够就停，
//      下次数据到了从断点继续，天然同时解决半包和粘包。
// 当前支持子集（T2/T3 范围，README 里写明边界）：
//   - 方法 GET/POST/HEAD（支持），PUT/DELETE（解析但是 405 + Allow）；
//   - HTTP/1.0 与 HTTP/1.1；Content-Length；Connection: keep-alive/close；
//   - Content-Length 在解析头部时立刻检查，超过 8MB 当场 413（不等 body 到齐）；
//   - 不支持 Transfer-Encoding: chunked（返回 501，避免和 Content-Length 混用造成请求走私）；
//   - 限制：请求行 ≤ 8KB、头部总长 ≤ 16KB、body ≤ 8MB（超了返回 413）。
class HttpParser {
public:
    enum class Status { kNeedMore, kComplete, kError };

    enum class Error {
        kNone,
        kBadRequest,           // 400
        kPayloadTooLarge,      // 413
        kLengthRequired,       // 411
        kNotImplemented,       // 501
        kVersionNotSupported,  // 505
    };

    // 吃掉 data[0..len) 里能处理的字节，consumed 返回实际消费的字节数。
    // kComplete 时 request() 是完整请求；调用方处理完后必须 reset() 才能解析下一个。
    Status consume(const char* data, std::size_t len, std::size_t& consumed) {
        std::size_t i = 0;
        while (i < len) {
            // body 阶段：按 Content-Length 精确收字节
            if (state_ == State::kBody) {
                const std::size_t need = content_length_ - body_.size();
                const std::size_t take = std::min(need, len - i);
                body_.append(data + i, take);
                i += take;
                if (body_.size() == content_length_) {
                    consumed = i;
                    finish_request();
                    return Status::kComplete;
                }
                continue;
            }

            // 请求行/头部阶段：一次处理一行（按 '\n' 切，'\r' 在 process_line 去掉）
            const char* nl = static_cast<const char*>(memchr(data + i, '\n', len - i));
            if (nl == nullptr) {
                line_.append(data + i, len - i);
                i = len;
                if (line_.size() > kMaxLine) {   // 一行太长：400，防止超长请求行/头部撑爆内存
                    set_error(Error::kBadRequest);
                    consumed = i;
                    return Status::kError;
                }
                break;
            }
            const std::size_t take = static_cast<std::size_t>(nl - (data + i)) + 1;
            line_.append(data + i, take);
            i += take;
            if (line_.size() > kMaxLine) {
                set_error(Error::kBadRequest);
                consumed = i;
                return Status::kError;
            }
            if (!process_line()) {
                consumed = i;
                return Status::kError;
            }
            // 头部结束且没有 body：当场完成（GET，或 Content-Length: 0 的 POST）
            if (state_ == State::kBody && content_length_ == 0) {
                consumed = i;
                finish_request();
                return Status::kComplete;
            }
        }
        consumed = i;
        return Status::kNeedMore;
    }

    const HttpRequest& request() const { return req_; }

    // 取出解析结果（move，避免大 body 拷贝）；取出后调用方必须 reset() 才能解析下一个请求
    HttpRequest take_request() { return std::move(req_); }

    int error_status() const {
        switch (error_) {
            case Error::kBadRequest: return 400;
            case Error::kPayloadTooLarge: return 413;
            case Error::kLengthRequired: return 411;
            case Error::kNotImplemented: return 501;
            case Error::kVersionNotSupported: return 505;
            case Error::kNone: break;
        }
        return 400;
    }

    void reset() {
        state_ = State::kRequestLine;
        error_ = Error::kNone;
        line_.clear();
        method_.clear();
        target_.clear();
        path_.clear();
        version_.clear();
        body_.clear();
        content_length_ = 0;
        has_content_length_ = false;
        keep_alive_ = true;
        header_bytes_ = 0;
        req_ = HttpRequest();   // 释放上一请求的 body 内存，避免 keep-alive 连接长期占着大 buffer
    }

private:
    enum class State { kRequestLine, kHeaders, kBody };

    static constexpr std::size_t kMaxLine = 8 * 1024;
    static constexpr std::size_t kMaxHeaderBytes = 16 * 1024;
    static constexpr std::size_t kMaxBody = 8 * 1024 * 1024;

    void set_error(Error e) { error_ = e; }

    bool process_line() {
        if (!line_.empty() && line_.back() == '\n') line_.pop_back();
        if (!line_.empty() && line_.back() == '\r') line_.pop_back();

        if (state_ == State::kRequestLine) {
            if (!parse_request_line()) return false;
            state_ = State::kHeaders;
            line_.clear();
            return true;
        }
        // 头部为空行 = 头部结束
        if (line_.empty()) {
            if (!finish_headers()) return false;
            line_.clear();
            return true;
        }
        header_bytes_ += line_.size() + 1;
        if (header_bytes_ > kMaxHeaderBytes) {
            set_error(Error::kBadRequest);
            return false;
        }
        if (!parse_header_line()) return false;
        line_.clear();
        return true;
    }

    bool parse_request_line() {
        const std::size_t sp1 = line_.find(' ');
        if (sp1 == std::string::npos) { set_error(Error::kBadRequest); return false; }
        const std::size_t sp2 = line_.find(' ', sp1 + 1);
        if (sp2 == std::string::npos) { set_error(Error::kBadRequest); return false; }
        method_ = line_.substr(0, sp1);
        target_ = line_.substr(sp1 + 1, sp2 - sp1 - 1);
        version_ = line_.substr(sp2 + 1);
        if (method_ != "GET" && method_ != "POST" && method_ != "HEAD" &&
            method_ != "PUT" && method_ != "DELETE") {
            set_error(Error::kNotImplemented);   // 未知方法 → 501（已知但不支持的 PUT/DELETE 走 405，见路由）
            return false;
        }
        if (target_.empty() || target_[0] != '/') { set_error(Error::kBadRequest); return false; }
        if (version_ == "HTTP/1.1") {
            keep_alive_ = true;
        } else if (version_ == "HTTP/1.0") {
            keep_alive_ = false;
        } else {
            set_error(Error::kVersionNotSupported);
            return false;
        }
        const std::size_t q = target_.find('?');
        path_ = (q == std::string::npos) ? target_ : target_.substr(0, q);
        return true;
    }

    bool parse_header_line() {
        const std::size_t colon = line_.find(':');
        if (colon == std::string::npos || colon == 0) { set_error(Error::kBadRequest); return false; }
        std::string name = line_.substr(0, colon);
        trim(name);
        to_lower(name);
        std::string value = line_.substr(colon + 1);
        trim(value);

        if (name == "content-length") {
            // 重复 Content-Length 直接 400：长度歧义是请求走私（request smuggling）的经典入口
            if (has_content_length_) { set_error(Error::kBadRequest); return false; }
            if (!parse_size(value, content_length_)) { set_error(Error::kBadRequest); return false; }
            has_content_length_ = true;
            if (content_length_ > kMaxBody) { set_error(Error::kPayloadTooLarge); return false; }
        } else if (name == "connection") {
            std::string v = value;
            to_lower(v);
            if (v.find("close") != std::string::npos) keep_alive_ = false;
            else if (v.find("keep-alive") != std::string::npos) keep_alive_ = true;
        } else if (name == "transfer-encoding") {
            set_error(Error::kNotImplemented);
            return false;
        }
        return true;
    }

    bool finish_headers() {
        if (method_ == "POST" && !has_content_length_) {
            set_error(Error::kLengthRequired);   // POST 必须有 Content-Length
            return false;
        }
        if (content_length_ > kMaxBody) {
            set_error(Error::kPayloadTooLarge);
            return false;
        }
        state_ = State::kBody;
        return true;
    }

    void finish_request() {
        req_.method = method_;
        req_.target = target_;
        req_.path = path_;
        req_.version = version_;
        req_.body = std::move(body_);   // 只搬指针，不拷贝 body
        req_.content_length = content_length_;
        req_.has_content_length = has_content_length_;
        req_.keep_alive = keep_alive_;
    }

    static bool parse_size(const std::string& s, std::size_t& out) {
        if (s.empty()) return false;
        std::size_t v = 0;
        for (const char ch : s) {
            if (ch < '0' || ch > '9') return false;
            const std::size_t digit = static_cast<std::size_t>(ch - '0');
            if (v > (static_cast<std::size_t>(-1) - digit) / 10) return false;   // 溢出
            v = v * 10 + digit;
        }
        out = v;
        return true;
    }

    static void trim(std::string& s) {
        std::size_t b = 0;
        while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
        std::size_t e = s.size();
        while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
        s = s.substr(b, e - b);
    }

    static void to_lower(std::string& s) {
        for (char& ch : s) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
    }

    State state_ = State::kRequestLine;
    Error error_ = Error::kNone;
    std::string line_;
    std::string method_;
    std::string target_;
    std::string path_;
    std::string version_;
    std::string body_;
    std::size_t content_length_ = 0;
    bool has_content_length_ = false;
    bool keep_alive_ = true;
    std::size_t header_bytes_ = 0;
    HttpRequest req_;
};
