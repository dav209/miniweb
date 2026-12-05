#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "SubReactor.hpp"

#define MAX_EVENT 1024

// 固定响应头：先拼头，Content-Length 由 body 长度决定（头部长度不固定，因为数字位数会变）
static std::string build_head(std::size_t body_len) {
    std::string head;
    head.reserve(128);
    head += "HTTP/1.1 200 OK\r\n";
    head += "Content-Type: text/plain\r\n";
    head += "Content-Length: ";
    head += std::to_string(body_len);
    head += "\r\n";
    head += "Connection: keep-alive\r\n";
    head += "\r\n";
    return head;
}

// 计算"总长度恰好 = total_bytes"时 body 该有多长。
// Content-Length 的十进制位数会改变头部长度（13 是 2 位、65444 是 5 位、1048482 是 7 位），
// 所以用不动点迭代把总长凑准（最多 2 次就收敛）。
static std::size_t calc_body_len(std::size_t total_bytes) {
    std::size_t body_len = total_bytes - 87;   // 87 = 头部固定部分（不含 Content-Length 数字）
    for (int i = 0; i < 4; ++i) {
        std::string head = build_head(body_len);
        body_len = total_bytes - head.size();
    }
    return body_len;
}

// 固定响应体（T2 起响应头由 SubReactor 按路由动态拼装，这里只负责 body）。
// body_len 由"响应总字节数"反推，保证 GET / 的总字节数与 T1/T0 基准一致（默认 102B）。
static std::string make_fixed_body(std::size_t body_len) {
    static const std::string kBodyPrefix = "Hello MiniWeb";   // 13 字节，与 T0 的 body 完全一致
    std::string body = kBodyPrefix;
    if (body_len > kBodyPrefix.size()) body.append(body_len - kBodyPrefix.size(), 'x');
    return body;
}

int setnonblocking(int fd){
    int old_option=fcntl(fd,F_GETFL);
    if(old_option==-1)
        return -1;
    int new_option=old_option|O_NONBLOCK;
    fcntl(fd,F_SETFL,new_option);
    return old_option;
}

int main(int argc,char *argv[]){
    if (argc < 2 || argc > 4) {
        fprintf(stderr, "Usage: %s <port> [response_bytes=102] [biz_sleep_us=0]\n", argv[0]);
        fprintf(stderr, "  response_bytes = GET / 固定响应的总字节数（头+体），最小 102；\n");
        fprintf(stderr, "  biz_sleep_us  = 业务里模拟的耗时（微秒，T3 压测对比用，默认 0）\n");
        return 1;
    }
    int port=atoi(argv[1]);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "invalid port: %s\n", argv[1]);
        return 1;
    }
    long resp_arg = 102;
    if (argc >= 3) {
        char* end = nullptr;
        errno = 0;
        long v = strtol(argv[2], &end, 10);
        if (errno != 0 || end == argv[2] || *end != '\0' || v <= 0) {
            fprintf(stderr, "invalid response_bytes: %s\n", argv[2]);
            return 1;
        }
        resp_arg = v;
    }
    // T3 压测用：业务里模拟耗时（微秒）。0 = 关闭；压测对比时用 1000（1ms）。
    int biz_sleep_us = 0;
    if (argc == 4) {
        char* end = nullptr;
        errno = 0;
        long v = strtol(argv[3], &end, 10);
        if (errno != 0 || end == argv[3] || *end != '\0' || v < 0 || v > 1000000) {
            fprintf(stderr, "invalid biz_sleep_us: %s（允许 0~1000000）\n", argv[3]);
            return 1;
        }
        biz_sleep_us = static_cast<int>(v);
    }
    if (resp_arg < 102) {
        fprintf(stderr, "response_bytes 至少 102（89 字节头 + 13 字节 body）\n");
        return 1;
    }
    if (static_cast<std::size_t>(resp_arg) > kWriteHighWater) {
        fprintf(stderr, "response_bytes 不能超过写缓冲上限 %zu（超过会被当成慢客户端直接断开）\n",
                kWriteHighWater);
        return 1;
    }
    const std::size_t resp_bytes = static_cast<std::size_t>(resp_arg);
    const std::size_t body_len = calc_body_len(resp_bytes);
    auto fixed_body = std::make_shared<const std::string>(make_fixed_body(body_len));
    const std::size_t head_len = build_head(body_len).size();
    printf("MiniWeb 模式=%s  GET / 固定响应=%zu 字节（头 %zu + body %zu）\n",
           kUseWriteBuf ? "写缓冲+EPOLLOUT" : "旧实现(send_all忙等)",
           head_len + body_len, head_len, body_len);
    printf("路由：GET /、其他路径 404、POST /echo；写缓冲上限 %zu 字节\n", kWriteHighWater);

    // ===== T3：线程池（业务 worker 线程）=====
    // 线程数选择依据：T3 的业务里含等待（用 sleep 模拟），属于 IO 密集型 → 2N（N = 逻辑核数）；
    // 如果业务是纯 CPU 密集，应该用 N+1（多留 1 个是为了个别线程缺页/调度时仍有线程可跑）。
    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    std::size_t worker_count = static_cast<std::size_t>(hw) * 2;
    if (worker_count > 64) worker_count = 64;   // 上限保护：避免核数很多时线程爆炸
    if (worker_count < 2) worker_count = 2;
    const bool trace = (getenv("MINIWEB_TRACE") != nullptr);
    ThreadPool pool(worker_count, 4096);
    printf("T3 模式=%s  线程池 workers=%zu（hardware_concurrency=%u，IO 密集 2N）队列上限=%zu\n",
           kInlineBiz ? "内联业务(对照组)" : "线程池+eventfd 投递",
           pool.worker_count(), hw, pool.max_queue());
    printf("业务模拟耗时=%d us%s\n", biz_sleep_us, trace ? "   trace=on" : "");

    int listen_fd=socket(AF_INET,SOCK_STREAM,0);
    if(listen_fd==-1){
        perror("socket");
        return 1;
    }
    int opt=1;
    setsockopt(listen_fd,SOL_SOCKET,SO_REUSEADDR,&opt,sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_port=htons(port);
    addr.sin_addr.s_addr=htonl(INADDR_ANY);

    // bind/listen 的返回值必须检查，否则端口被占或权限不足时程序"活着"但根本没监听
    if(bind(listen_fd,(struct sockaddr*)&addr,sizeof(addr))==-1){
        perror("bind");
        close(listen_fd);
        return 1;
    }
    // T1 把 backlog 从 128 提到 SOMAXCONN：T0 基线在 c=1000/2000 时出现过建连重试的痕迹
    //（Little's Law 对不上、accept 次数比预期多 4 次），根因就是 backlog 128 < 并发连接数
    if(listen(listen_fd,SOMAXCONN)==-1){
        perror("listen");
        close(listen_fd);
        return 1;
    }
    printf("Epoll Server listening on port %d...\n", port);
    fflush(stdout);

    // listen_fd 也设成非阻塞，accept 不会被假事件/异常连接卡住
    if(setnonblocking(listen_fd)==-1){
        perror("setnonblocking listen_fd");
        close(listen_fd);
        return 1;
    }

//1创建事件表
    int epfd=epoll_create1(0);
    if (epfd == -1) {
        perror("epoll_create1");
        return 1;
    }
//2.注册
    struct epoll_event ev;
    memset(&ev,0,sizeof(ev));
    ev.data.fd=listen_fd;
    ev.events=EPOLLIN;
    if(epoll_ctl(epfd,EPOLL_CTL_ADD,listen_fd,&ev)==-1){
        perror("epoll_ctl add listen_fd");
        close(listen_fd);
        close(epfd);
        return 1;
    }
    struct epoll_event events[MAX_EVENT];
    std::vector<SubReactor*> reactors;
    std::vector<std::thread> threads;
    for(int i=0;i<4;i++){
        SubReactor* reactor=new SubReactor(fixed_body, &pool, biz_sleep_us, i, trace);
        reactors.push_back(reactor);
        threads.emplace_back([reactor](){
            reactor->loop();
        });
        threads.back().detach();
    }
    std::size_t accept_count=0;
    int rr_index=0;

    while(1){
        int nfds=epoll_wait(epfd,events,MAX_EVENT,-1);
        if (nfds == -1) {
            if(errno==EINTR)
                continue;
            perror("epoll_wait");
            break;
        }
        for(int i=0;i<nfds;i++){
            int current_fd=events[i].data.fd;

            if(current_fd!=listen_fd)
                continue;

            // listen_fd 是电平触发：一次事件可能对应多个待 accept 连接。
            // T0 一次事件只 accept 一个，高并发建连时 accept 队列会排长队；
            // 循环 accept 到 EAGAIN 是标准做法，也是把 backlog 提到 SOMAXCONN 之后必须配套的改动。
            while(true){
                struct sockaddr_in cli;
                socklen_t clen=sizeof(cli);
                // 用 accept4 一次性拿到非阻塞 fd，避免"先 setnonblocking 再判 -1"的顺序错误
                int client_fd=accept4(listen_fd,(struct sockaddr*)&cli,&clen,
                                      SOCK_NONBLOCK|SOCK_CLOEXEC);
                if(client_fd==-1){
                    if(errno==EAGAIN||errno==EWOULDBLOCK)
                        break;
                    if(errno==EINTR||errno==ECONNABORTED)
                        continue;
                    perror("accept4");
                    break;
                }
                ++accept_count;
                // accept 日志从"每连接一行 printf+fflush"降级为"每 1000 次一行"：
                // T0 基线里 3605 次 accept 打印在建连阶段是纯开销，会污染 QPS 数据
                if(accept_count % 1000 == 0){
                    printf("accept count=%zu (recent fd=%d)\n", accept_count, client_fd);
                    fflush(stdout);
                }
                reactors[rr_index]->add_client(client_fd);
                rr_index=(rr_index+1)%(int)reactors.size();
            }
        }
    }
    close(listen_fd);
    close(epfd);
    return 0;
}
