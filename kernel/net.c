#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "net.h"

// xv6's ethernet and IP addresses
static uint8 local_mac[ETHADDR_LEN] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint32 local_ip = MAKE_IP_ADDR(10, 0, 2, 15);

// qemu host's ethernet address.
static uint8 host_mac[ETHADDR_LEN] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

static struct spinlock netlock;

#define NET_PORTS 16
#define NET_QUEUE 16

struct received_packet {
  char *buf;
  int offset;
  int len;
  uint32 src;
  uint16 sport;
};

struct bound_port {
  int used;
  int port;
  int read;
  int write;
  int count;
  struct received_packet packets[NET_QUEUE];
};

#define MAX_UDP_PORTS 32
#define UDP_QUEUE_SIZE 16

struct udp_packet {
  char *buf;          // 完整收到的网络包
  int payload_len;    // UDP payload 长度

  uint32 src_ip;      // 源 IP，主机字节序
  uint16 src_port;    // 源端口，主机字节序
};

struct udp_port {
  int used;           // 该槽位是否已经 bind
  uint16 port;        // bind 的 UDP 端口

  int head;           // 队头
  int tail;           // 队尾
  int count;          // 当前缓存 packet 数

  struct udp_packet queue[UDP_QUEUE_SIZE];
};

static struct udp_port udp_ports[MAX_UDP_PORTS];

static struct bound_port ports[NET_PORTS];

static struct bound_port *
find_port(int port)
{
  for(int i = 0; i < NET_PORTS; i++)
    if(ports[i].used && ports[i].port == port)
      return &ports[i];
  return 0;
}

void
netinit(void)
{
  initlock(&netlock, "netlock");
  memset(udp_ports, 0, sizeof(udp_ports));
}


//
// bind(int port)
// prepare to receive UDP packets address to the port,
// i.e. allocate any queues &c needed.
//
uint64
sys_bind(void)
{
  int port_arg;
  argint(0, &port_arg);

  uint16 port = (uint16)port_arg;

  acquire(&netlock);

  // 如果已经绑定过这个端口，直接认为成功。
  for(int i = 0; i < MAX_UDP_PORTS; i++){
    if(udp_ports[i].used &&
       udp_ports[i].port == port){
      release(&netlock);
      return 0;
    }
  }

  // 找一个空槽位。
  for(int i = 0; i < MAX_UDP_PORTS; i++){
    if(!udp_ports[i].used){
      udp_ports[i].used = 1;
      udp_ports[i].port = port;

      udp_ports[i].head = 0;
      udp_ports[i].tail = 0;
      udp_ports[i].count = 0;

      memset(udp_ports[i].queue,
             0,
             sizeof(udp_ports[i].queue));

      release(&netlock);
      return 0;
    }
  }

  // 没有空槽位。
  release(&netlock);
  return -1;
}

//
// unbind(int port)
// release any resources previously created by bind(port);
// from now on UDP packets addressed to port should be dropped.
//
uint64
sys_unbind(void)
{
  int port;
  argint(0, &port);
  acquire(&netlock);
  struct bound_port *bound = find_port(port);
  if(bound == 0){
    release(&netlock);
    return -1;
  }
  while(bound->count > 0){
    kfree(bound->packets[bound->read].buf);
    bound->read = (bound->read + 1) % NET_QUEUE;
    bound->count--;
  }
  bound->used = 0;
  wakeup(bound);
  release(&netlock);
  return 0;
}

//
// recv(int dport, int *src, short *sport, char *buf, int maxlen)
// if there's a received UDP packet already queued that was
// addressed to dport, then return it.
// otherwise wait for such a packet.
//
// sets *src to the IP source address.
// sets *sport to the UDP source port.
// copies up to maxlen bytes of UDP payload to buf.
// returns the number of bytes copied,
// and -1 if there was an error.
//
// dport, *src, and *sport are host byte order.
// bind(dport) must previously have been called.
//
uint64
sys_recv(void)
{
  int dport_arg;
  int maxlen;

  uint64 src_addr;
  uint64 sport_addr;
  uint64 buf_addr;

  // recv(short dport,
  //      int *src,
  //      short *sport,
  //      char *buf,
  //      int maxlen)

  argint(0, &dport_arg);
  argaddr(1, &src_addr);
  argaddr(2, &sport_addr);
  argaddr(3, &buf_addr);
  argint(4, &maxlen);

  if(maxlen < 0)
    return -1;

  uint16 dport = (uint16)dport_arg;

  acquire(&netlock);

  struct udp_port *p = 0;

  // 找 bind(dport) 创建的 port。
  for(int i = 0; i < MAX_UDP_PORTS; i++){
    if(udp_ports[i].used &&
       udp_ports[i].port == dport){

      p = &udp_ports[i];
      break;
    }
  }

  // recv() 之前没有 bind()
  if(p == 0){
    release(&netlock);
    return -1;
  }

  /*
   * 没有 packet 时不能立即返回，
   * 要等待 ip_rx() 收到 packet。
   */
  while(p->count == 0){

    if(killed(myproc())){
      release(&netlock);
      return -1;
    }

    /*
     * sleep() 会：
     *
     * 1. 原子地释放 netlock
     * 2. 让当前进程睡眠
     * 3. wakeup(p) 后重新获得 netlock
     */
    sleep(p, &netlock);
  }

  /*
   * FIFO：
   * 从队头取最早到达的 packet。
   */
  struct udp_packet packet =
      p->queue[p->head];

  memset(&p->queue[p->head],
         0,
         sizeof(struct udp_packet));

  p->head =
      (p->head + 1) % UDP_QUEUE_SIZE;

  p->count--;

  release(&netlock);

  /*
   * packet.buf：
   *
   * Ethernet
   *    ↓
   * IP
   *    ↓
   * UDP
   *    ↓
   * payload
   */
  char *payload =
      packet.buf +
      sizeof(struct eth) +
      sizeof(struct ip) +
      sizeof(struct udp);

  int copylen = packet.payload_len;

  if(copylen > maxlen)
    copylen = maxlen;

  struct proc *proc = myproc();

  /*
   * src 是用户地址：
   * 把 source IP 拷回用户空间。
   */
  if(copyout(proc->pagetable,
             src_addr,
             (char *)&packet.src_ip,
             sizeof(packet.src_ip)) < 0){
    kfree(packet.buf);
    return -1;
  }

  /*
   * source port
   */
  if(copyout(proc->pagetable,
             sport_addr,
             (char *)&packet.src_port,
             sizeof(packet.src_port)) < 0){
    kfree(packet.buf);
    return -1;
  }

  /*
   * UDP payload
   */
  if(copylen > 0){
    if(copyout(proc->pagetable,
               buf_addr,
               payload,
               copylen) < 0){

      kfree(packet.buf);
      return -1;
    }
  }

  /*
   * packet 已经成功消费，
   * 必须释放 e1000 接收时分配的 page。
   */
  kfree(packet.buf);

  return copylen;
}

// This code is lifted from FreeBSD's ping.c, and is copyright by the Regents
// of the University of California.
static unsigned short
in_cksum(const unsigned char *addr, int len)
{
  int nleft = len;
  const unsigned short *w = (const unsigned short *)addr;
  unsigned int sum = 0;
  unsigned short answer = 0;

  /*
   * Our algorithm is simple, using a 32 bit accumulator (sum), we add
   * sequential 16 bit words to it, and at the end, fold back all the
   * carry bits from the top 16 bits into the lower 16 bits.
   */
  while (nleft > 1)  {
    sum += *w++;
    nleft -= 2;
  }

  /* mop up an odd byte, if necessary */
  if (nleft == 1) {
    *(unsigned char *)(&answer) = *(const unsigned char *)w;
    sum += answer;
  }

  /* add back carry outs from top 16 bits to low 16 bits */
  sum = (sum & 0xffff) + (sum >> 16);
  sum += (sum >> 16);
  /* guaranteed now that the lower 16 bits of sum are correct */

  answer = ~sum; /* truncate to 16 bits */
  return answer;
}

//
// send(int sport, int dst, int dport, char *buf, int len)
//
uint64
sys_send(void)
{
  struct proc *p = myproc();
  int sport;
  int dst;
  int dport;
  uint64 bufaddr;
  int len;

  argint(0, &sport);
  argint(1, &dst);
  argint(2, &dport);
  argaddr(3, &bufaddr);
  argint(4, &len);

  int total = len + sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp);
  if(total > PGSIZE)
    return -1;

  char *buf = kalloc();
  if(buf == 0){
    printf("sys_send: kalloc failed\n");
    return -1;
  }
  memset(buf, 0, PGSIZE);

  struct eth *eth = (struct eth *) buf;
  memmove(eth->dhost, host_mac, ETHADDR_LEN);
  memmove(eth->shost, local_mac, ETHADDR_LEN);
  eth->type = htons(ETHTYPE_IP);

  struct ip *ip = (struct ip *)(eth + 1);
  ip->ip_vhl = 0x45; // version 4, header length 4*5
  ip->ip_tos = 0;
  ip->ip_len = htons(sizeof(struct ip) + sizeof(struct udp) + len);
  ip->ip_id = 0;
  ip->ip_off = 0;
  ip->ip_ttl = 100;
  ip->ip_p = IPPROTO_UDP;
  ip->ip_src = htonl(local_ip);
  ip->ip_dst = htonl(dst);
  ip->ip_sum = in_cksum((unsigned char *)ip, sizeof(*ip));

  struct udp *udp = (struct udp *)(ip + 1);
  udp->sport = htons(sport);
  udp->dport = htons(dport);
  udp->ulen = htons(len + sizeof(struct udp));

  char *payload = (char *)(udp + 1);
  if(copyin(p->pagetable, payload, bufaddr, len) < 0){
    kfree(buf);
    printf("send: copyin failed\n");
    return -1;
  }

  e1000_transmit(buf, total);

  return 0;
}

void
ip_rx(char *buf, int len)
{
  // 这段不要删，官方测试会观察这个输出。
  static int seen_ip = 0;
  if(seen_ip == 0)
    printf("ip_rx: received an IP packet\n");
  seen_ip = 1;

  // 至少需要 Ethernet + IP + UDP header。
  if(len < sizeof(struct eth) +
           sizeof(struct ip) +
           sizeof(struct udp)){
    kfree(buf);
    return;
  }

  // Ethernet header
  struct eth *eth = (struct eth *)buf;

  // IP header 紧跟 Ethernet header
  struct ip *ip = (struct ip *)(eth + 1);

  // 只处理 UDP。
  if(ip->ip_p != IPPROTO_UDP){
    kfree(buf);
    return;
  }

  // 本实验的 packet 使用 20-byte IP header，
  // UDP header 紧跟在 struct ip 后面。
  struct udp *udp = (struct udp *)(ip + 1);

  // 网络字节序 -> 主机字节序
  uint16 dport = ntohs(udp->dport);
  uint16 sport = ntohs(udp->sport);
  uint32 src_ip = ntohl(ip->ip_src);

  // UDP length 包含：
  // UDP header + UDP payload
  int udp_len = ntohs(udp->ulen);

  if(udp_len < sizeof(struct udp)){
    kfree(buf);
    return;
  }

  int payload_len =
      udp_len - sizeof(struct udp);

  // 防止坏 packet 导致越界。
  int available =
      len -
      sizeof(struct eth) -
      sizeof(struct ip) -
      sizeof(struct udp);

  if(payload_len > available){
    kfree(buf);
    return;
  }

  acquire(&netlock);

  // 找这个 destination port 对应的 bind slot。
  struct udp_port *p = 0;

  for(int i = 0; i < MAX_UDP_PORTS; i++){
    if(udp_ports[i].used &&
       udp_ports[i].port == dport){

      p = &udp_ports[i];
      break;
    }
  }

  // 没有 bind 这个端口。
  if(p == 0){
    release(&netlock);

    kfree(buf);
    return;
  }

  // 每个端口最多只能保存 16 个 packet。
  if(p->count >= UDP_QUEUE_SIZE){
    release(&netlock);

    kfree(buf);
    return;
  }

  // 加到队尾。
  struct udp_packet *packet =
      &p->queue[p->tail];

  packet->buf = buf;
  packet->payload_len = payload_len;
  packet->src_ip = src_ip;
  packet->src_port = sport;

  p->tail =
      (p->tail + 1) % UDP_QUEUE_SIZE;

  p->count++;

  // 可能有 recv() 正在等待这个 port。
  wakeup(p);

  release(&netlock);
}

//
// send an ARP reply packet to tell qemu to map
// xv6's ip address to its ethernet address.
// this is the bare minimum needed to persuade
// qemu to send IP packets to xv6; the real ARP
// protocol is more complex.
//
void
arp_rx(char *inbuf)
{
  static int seen_arp = 0;

  if(seen_arp){
    kfree(inbuf);
    return;
  }
  printf("arp_rx: received an ARP packet\n");
  seen_arp = 1;

  struct eth *ineth = (struct eth *) inbuf;
  struct arp *inarp = (struct arp *) (ineth + 1);

  char *buf = kalloc();
  if(buf == 0)
    panic("send_arp_reply");
  
  struct eth *eth = (struct eth *) buf;
  memmove(eth->dhost, ineth->shost, ETHADDR_LEN); // ethernet destination = query source
  memmove(eth->shost, local_mac, ETHADDR_LEN); // ethernet source = xv6's ethernet address
  eth->type = htons(ETHTYPE_ARP);

  struct arp *arp = (struct arp *)(eth + 1);
  arp->hrd = htons(ARP_HRD_ETHER);
  arp->pro = htons(ETHTYPE_IP);
  arp->hln = ETHADDR_LEN;
  arp->pln = sizeof(uint32);
  arp->op = htons(ARP_OP_REPLY);

  memmove(arp->sha, local_mac, ETHADDR_LEN);
  arp->sip = htonl(local_ip);
  memmove(arp->tha, ineth->shost, ETHADDR_LEN);
  arp->tip = inarp->sip;

  e1000_transmit(buf, sizeof(*eth) + sizeof(*arp));

  kfree(inbuf);
}

void
net_rx(char *buf, int len)
{
  struct eth *eth = (struct eth *) buf;

  if(len >= sizeof(struct eth) + sizeof(struct arp) &&
     ntohs(eth->type) == ETHTYPE_ARP){
    arp_rx(buf);
  } else if(len >= sizeof(struct eth) + sizeof(struct ip) &&
     ntohs(eth->type) == ETHTYPE_IP){
    ip_rx(buf, len);
  } else {
    kfree(buf);
  }
}
