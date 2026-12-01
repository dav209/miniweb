#include<stdio.h>
#include <arpa/inet.h>
#include<string.h>
#include<stdint.h>
//输入一个无符号的十六进制变量按地址一个字节一个地输出
void printbybyte(uint32_t a, char type) {
    if(type=='n'){
         a=htonl(a);
        printf("网络序\n");
    }
    else if(type=='h')
        printf("主机序\n");
    unsigned char *p=(unsigned char*)&a;
    for(size_t i=0;i<sizeof(a);i++){
        printf("地址%p:%02x\n",(void*)(p+i),p[i]);
    }
}
//ip字符串转整数，逐个字节打印
void print_pton(const char *ip){
    struct in_addr addr;
    int result=inet_pton(AF_INET,ip,&addr);
    if(result==1){
        printbybyte(addr.s_addr,'h');
    }
    else if(result==0){
        printf("输入错误\n");
    }
    else
    {
        printf("协议错误\n");
    }

}

void print_ntoa(uint32_t ip){
    struct in_addr addr;
    addr.s_addr=ip;
    char* ipstring=inet_ntoa(addr);
    if (ipstring == NULL) {
    printf("inet_ntoa 失败\n");
    return;
    }
    printf("ip字符串: %s\n", ipstring);
}

void print_ntop(uint32_t ip){
    struct in_addr addr;
    addr.s_addr=ip;
    char buf[INET_ADDRSTRLEN];
    const char* ipstring=inet_ntop(AF_INET,&addr,buf,sizeof(buf));
    if (ipstring == NULL) {
        perror("inet_ntop");
        return;
    }
    printf("ip字符串: %s\n", ipstring);

}
int main(void) {
    /* ============================================================
     * 测试1：定义 int 变量 0x12345678，用 char * 逐字节打印，
     *        验证机器是大端还是小端
     * ============================================================ */
    printf("===== 测试1：验证机器字节序 =====\n");
    {
        uint32_t x = 0x12345678;
        printbybyte(x, 'h');

        unsigned char *p = (unsigned char *)&x;
        printf("逐字节：");
        for (size_t i = 0; i < sizeof(x); i++) {
            printf("%02x ", p[i]);
        }
        printf("\n");

        if (p[0] == 0x78) {
            printf("结论：小端序（低地址存低位字节）\n");
        } else if (p[0] == 0x12) {
            printf("结论：大端序（低地址存高位字节）\n");
        } else {
            printf("结论：无法判断\n");
        }
    }
    printf("\n");

    /* ============================================================
     * 测试2：0x12345678 用 htonl() 转换，逐字节打印，对比前后内存
     * ============================================================ */
    printf("===== 测试2：htonl 转换前后对比 =====\n");
    {
        uint32_t host = 0x12345678;

        printf("--- 转换前 ---\n");
        printbybyte(host, 'h');

        printf("--- 转换后 ---\n");
        printbybyte(host, 'n');

        uint32_t net = htonl(host);
        unsigned char *ph = (unsigned char *)&host;
        unsigned char *pn = (unsigned char *)&net;
        if (memcmp(ph, pn, sizeof(host)) == 0) {
            printf("前后内存相同：本机是大端，htonl 为空操作\n");
        } else {
            printf("前后内存不同：本机是小端，htonl 把字节反转成网络序（大端）\n");
        }
    }
    printf("\n");

    /* ============================================================
     * 测试3：inet_pton() 把 "192.168.1.100" 转成整数，逐字节打印
     * ============================================================ */
    printf("===== 测试3：inet_pton 字符串转整数 =====\n");
    print_pton("192.168.1.100");
    printf("\n");

    /* ============================================================
     * 测试4：inet_ntoa() 和 inet_ntop() 把整数转回字符串，
     *        观察输出区别
     * ============================================================ */
    printf("===== 测试4：inet_ntoa vs inet_ntop =====\n");
    {
        /* 192.168.1.100 的网络字节序值是 0xC0A80164 */
        uint32_t ip = 0xC0A80164;
        print_ntoa(ip);
        print_ntop(ip);

        printf("\n对同一个地址，两者字符串输出相同。\n");
        printf("区别：inet_ntoa 返回静态缓冲区，连续调用会覆盖；\n");
        printf("      inet_ntop 使用调用者缓冲区，且支持 IPv6。\n");
    }
    printf("\n");

    return 0;
}