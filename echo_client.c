#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/sendfile.h>
#define BUF_SIZE 1024

int main(int argc, char *argv[]) {
    if(argc!=3){
        fprintf(stderr,"Usage:%s <ip> <port>\n",argv[0]);
        return 1;
    }
    const char * ip=argv[1];
    int port =atoi(argv[2]);

    int fd=socket(AF_INET,SOCK_STREAM,0);
     if (fd == -1) {
        perror("socket");
        return 1;
    }

    struct sockaddr_in server_addr;
    memset(&server_addr,0,sizeof(server_addr));
    server_addr.sin_family=AF_INET;
    server_addr.sin_port=htons(port);
    if (inet_pton(AF_INET, ip, &server_addr.sin_addr) <= 0) {
        perror("inet_pton");
        close(fd);
        return 1;
    }
    if(connect(fd,(struct sockaddr*)&server_addr,sizeof(server_addr))==-1){
        perror("connect");
        close(fd);
        return 1;
    }
    char *str1 = "Hello  ";
    char *str2 = "from writev\n";
    struct iovec iov[2];
    iov[0].iov_base = str1;
    iov[0].iov_len = strlen(str1);
    iov[1].iov_base = str2;
    iov[1].iov_len = strlen(str2);

    ssize_t n=writev(fd,iov,2);
    printf("Client sent %ld bytes via writev\n", n);

    char buf[BUF_SIZE];
    ssize_t i;
    i=recv(fd,buf,BUF_SIZE-1,0);
    if(i>0){
        buf[i] = '\0';
        printf("Echo: %s", buf); 
    }
    close(fd);

    return 0;
}