#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <fcntl.h>
#include <sys/stat.h>

int main(int argc, char *argv[]) {
    if(argc != 2){
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return 1;
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(atoi(argv[1]));

    bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr));
    listen(listen_fd, 5);

    while(1){
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
        if(client_fd == -1) continue;

        printf("Client connected: %s:%d\n", inet_ntoa(client_addr.sin_addr), ntohs(client_addr.sin_port));

        int file_fd = open("bigfile", O_RDONLY);
        if (file_fd == -1) {
            perror("open bigfile");
            close(client_fd);
            continue;
        }

        struct stat stat_buf;
        fstat(file_fd, &stat_buf);
        off_t offset = 0;

        // 零拷贝发送文件，直到发完
        ssize_t ret = sendfile(client_fd, file_fd, &offset, stat_buf.st_size);
        printf("sendfile sent %ld bytes (file size: %ld)\n", ret, stat_buf.st_size);

        // 关键：一定要关闭文件 fd，否则 fd 泄漏！
        close(file_fd);
        close(client_fd);
        printf("Client disconnected\n");
    }
    return 0;
}