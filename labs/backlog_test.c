#include <stdio.h>
#include <sys/socket.h>
#include <stdint.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
int main(int argc,char* argv[]){
    if(argc<=2)
        return 1;
    const char * ip=argv[1];
    int port=atoi(argv[2]);
    struct sockaddr_in addr;
    memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET;
    addr.sin_port=htons(port);
    inet_pton(AF_INET,ip,&addr.sin_addr);

    int fd=socket(PF_INET,SOCK_STREAM,0);
    if(fd<0){
        perror("socket");
        return 1;
    }
    int ret=bind(fd,(struct sockaddr*)&addr,sizeof(addr));
    if(ret<0){
        perror("bind");
        close(fd);
        return 1;
    }
    ret=listen(fd,2);
    if(ret<0){
        perror("listen");
        close(fd);
        return 1;
    }
    printf("sleep30\n");
    fflush(stdout);
    sleep(300);
    close(fd);
    return 0;
}