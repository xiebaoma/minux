#ifndef MINUX_UAPI_ICMP_H
#define MINUX_UAPI_ICMP_H

#define ICMP_ECHOREPLY 0
#define ICMP_ECHO 8
#define ICMP_HEADER_LEN 8U

/* Echo 消息在线路上的头部。所有多字节字段使用网络字节序。 */
struct minux_icmp_echo {
	unsigned char type, code;
	unsigned short checksum, id, seq;
};

#endif /* MINUX_UAPI_ICMP_H */
