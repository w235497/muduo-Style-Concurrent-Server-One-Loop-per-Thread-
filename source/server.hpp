#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <vector>
#include <cstring>
#include <string>
#include <cstdio>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <cerrno>
#include <cstddef>
#include <functional>
#include <sys/epoll.h>
#include <unordered_map>
#include <cstdlib>

#define MAX_LISTEN 1024
#define BUFFER_DEFAULT_SIZE 1024

//负责管理一块字节存储空间:记录哪些字节已经写好、可以读取
class Buffer
{
private:
    std::vector<char> _buffer;
    std::uint64_t _reader_idx;//下一次要读的字节在哪一格
    std::uint64_t _writer_idx;//下一次要从哪一格开始写

public:
    Buffer()//默认构造
        :_buffer(BUFFER_DEFAULT_SIZE)
        ,_reader_idx(0)
        ,_writer_idx(0)
        {}

    //返回底层存储区第一个字节的地址
    char* Begin()
    {
        return _buffer.data();
    }

    //返回下一次写入的起始地址
    char* WritePosition()
    {
        return Begin() + _writer_idx;
    }

    //返回已经写好、尚未读走的字节数
    std::uint64_t ReadAbleSize()
    {
        return  _writer_idx - _reader_idx;
    }

    //返回从当前写下标到存储区末尾还能连续写多少字节
    std::uint64_t TailIdleSize()
    {
        return _buffer.size() - _writer_idx;
    }

    //调用当前已经写好的len字节，且len不能超过尾部空闲空间，它把写下标向后移len
    void MoveWriteOffset(std::uint64_t len)
    {
        assert(len <= TailIdleSize());
        _writer_idx += len;
    }

    //返回第一个未读字节的地址
    char* ReadPosition()
    {
        return Begin() + _reader_idx;
    }

    //返回缓冲区头部已经读过，可以复用的字节数
    std::uint64_t HeadIdleSize()
    {
        return _reader_idx;
    }

    //当前这len个字节已经处理完，下一次从它们后面开始读
    void MoveReadOffset(std::uint64_t len)
    {
        assert(len <= ReadAbleSize());
        _reader_idx += len;
    }

    //准备len个可以连续写入到字节
    void EnsureWriteSpace(std::uint64_t len)
    {
        //情况一:从当前写下标往后，已经放得下
        if(TailIdleSize() >= len)
            return;

        //情况二:头尾加起来放得下，把未读数据搬到开头
        if(HeadIdleSize() + TailIdleSize() >= len)
        {
            const std::uint64_t readable = ReadAbleSize();
            std::copy(ReadPosition(),ReadPosition() + readable,Begin());

            _reader_idx = 0;
            _writer_idx = readable;
        }
        else
        {
            //情况三:头尾加起来也放不下，直接把未卜扩到够用
            _buffer.resize(_writer_idx + len);
        }
    }

    //在可读区域内查找第一个换行
    char* FindCRLF()
    {
        return static_cast<char*>(std::memchr(ReadPosition(), '\n',ReadAbleSize()));
    }

    //复制指定数量的可读字节，读下标留在原处
    std::string ReadAsString(std::uint64_t len)
    {
        assert(len <= ReadAbleSize());
        return std::string(ReadPosition(),len);
    }

    //查看第一条完整的行
    std::string GetLine()
    {
        char* newline = FindCRLF();
        if(newline == nullptr)
            return "";
        return ReadAsString(newline - ReadPosition() + 1);
    }

    // 取出这一行，然后越过已取出的字节
    std::string GetLineAndPop()
    {
        std::string line = GetLine();
        MoveReadOffset(line.size());
        return line;
    }
};


class Socket
{
private:
    int _sockfd;
public:
    Socket()
    :_sockfd(-1)
    {}

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    explicit Socket(int fd)
        : _sockfd(fd)
        {}

    ~Socket()
    {
        Close();

    }

    //  返回socketfd
    int Fd()
    {
        return _sockfd;
    }

    // 创建ipv4,tcp的sockfd
    bool Create()
    {
        if(_sockfd != -1)
            return true;

        //ipv4 ,tcp接口 SOCK_STREAM：对应TCP有序传输
        _sockfd = ::socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        if(_sockfd == -1)
        {
            std::perror("socket");
            return false;
        }
        return true;
    }

    //给当前套接字绑定本机IPV4地址和端口
    bool Bind(const std::string& ip,std::uint16_t port)
    {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;//地址族:IPV4
        addr.sin_port = htons(port);//把端口号转成网络字节

        //把ip文本转成二进制地址，写入sin_addr
        if(::inet_pton(AF_INET,ip.c_str(),&addr.sin_addr) != 1)
        {
            std::fprintf(stderr,"无效的IPV4地址: %s\n",ip.c_str());
            return false;
        }

        //把_sockfd 绑定到 addr 所描述的本地地址（IP + 端口）上。
        if(::bind(_sockfd,reinterpret_cast<const sockaddr*>(&addr),sizeof(addr)) < 0)
        {
            std::perror("bind");
            return false;
        }
        return true;
    }

    // 把已经绑定地址的套接字进入监听状态
    bool Listen(int backlog = MAX_LISTEN)
    {
        if(::listen(_sockfd,backlog) < 0)
        {
            std::perror("listen");
            return false;
        }
        return true;
    }

    //从监听套接字取出一个连接，成功返回通信fd,失败返回-1
    int Accept()
    {
        //从监听队列里取出一个已建立的连接，并拿到一个专属于这个客户端的新fd
        int client_fd = ::accept(_sockfd,nullptr,nullptr);
        if(client_fd < 0)
        {
            std::perror("accept");
        }
        return client_fd;
    }

    //把本次收到的n个字节放进buf
    ssize_t Recv(void* buf,std::size_t len,int flag = 0)
    {
        ssize_t n;
        do
        {
            n = ::recv(_sockfd,buf,len,flag);//从_sockfd这个端口最多读len个数据到buf中
        } while (n < 0 && errno == EINTR);
        return n;
    }

    //用同一通信fd，把这n个字节发回
    ssize_t Send(const void* buf,std::size_t len,int flag = 0)
    {
        ssize_t n;
        do
        {
            //MSG_NOSIGNAL:当对端已经关闭连接时，不要让内核给本进程发 SIGPIPE
            //SIGPIPE 默认动作 = 终止进程​
            n = ::send(_sockfd,buf,len,flag | MSG_NOSIGNAL);//给sockfd这个端口从buf里面发送len的长度的数据，且如果对方关闭了就不发
        }while(n < 0 && errno == EINTR);
        return n;
    }

    //不阻塞接收数据，就是有数据就接收，没有也不会在这里阻塞，直接去执行别的
    ssize_t NonBlockRecv(void* buf,std::size_t len)
    {
        //MSG_DONTWAIT:这一次调用接收数据有就去执行，没有也不会在这里阻塞，就直接去执行别的了
        return Recv(buf,len,MSG_DONTWAIT);
    }

    //不阻塞发送数据，有数据就发送，没有也不会在这里阻塞，而是去执行别的
    ssize_t NonBlockSend(const void* buf,std::size_t len)
    {
        return Send(buf,len,MSG_DONTWAIT);
    }

    //关闭sockfd
    void Close()
    {
        if(_sockfd != -1)
        {
            ::close(_sockfd);
            _sockfd = -1;
        }
    }
};


//如何记住一个fd的两种事件
class Channel
{
private:
    using EventCallback = std::function<void()>;

    int _fd;
    std::uint32_t _events;//希望内核以后通知哪些事件
    std::uint32_t _revents;//本轮收到了哪些就绪通知
    EventCallback _read_callback;
    EventCallback _write_callback;

public:
    explicit Channel(int fd)
        :_fd(fd)//本次对应的fd
        ,_events(0)
        ,_revents(0)
        {}

    // 返回fd
    int Fd()  const
    {
        return _fd;
    }

    // 让内核通知哪些事件
    std::uint32_t Events()  const
    {
        return _events;
    }


    //  查询关注列表
    //看看有没有读权限
    bool ReadAble() const
    {
        //EPOLLIN = 0001 关注读
        //EPOLLOUT = 0100 关注写
        return (_events & EPOLLIN) != 0;
    }

    //看看有没有写权限
    bool WriteAble() const
    {
        return (_events & EPOLLOUT) != 0;
    }

    //EPOLLIN   = 0001    关注读
    //EPOLLOUT  = 0100    关注写
    //读和写都有 = 0101    十进制的 5

    //打开一个方向，保留其他方向
    void EnableRead()
    {
        _events |= EPOLLIN;//打开读位
    }

    //打开写位
    void EnableWrite()
    {
        _events |= EPOLLOUT;//打开写位，原来的读位还在
    }

    //关闭一个方向，保留其他方向
    //关闭读位
    void DisableRead()
    {
        _events &= ~EPOLLIN; //关掉读位
    }

    //关掉写位
    void DisableWrite()
    {
        _events &= ~EPOLLOUT;//关掉写位
    }

    //清空这个Channel的关注列表
    void DisableAll()
    {
        _events = 0;
    }

    //做了多大的事情
    void SetREvents(std::uint32_t events)
    {
        _revents = events;
    }


    //  记录把什么放进去了，保存可读时要执行的函数
    void SetReadCallback(const EventCallback& cb)
    {
        _read_callback = cb;
    }

    //把fn保存到_write_callback，约定收到写通知时执行这段代码
    void SetWriteCallback(const EventCallback& cb)
    {
        _write_callback = cb;
    }

    //查看报告，现在去做
    void HandleEvent()
    {
        //EPOLLIN:表示当前fd可读，且_read_callback里面有函数
        if ((_revents & EPOLLIN) != 0 && _read_callback)
            _read_callback();

        //EPOLLOUT这个 fd 能写的时候请通知我
        if((_revents & EPOLLOUT) != 0 && _write_callback)
            _write_callback();
    }
};

//poller：怎样从fd找到对应的Channel
class Poller
{
private:
    int _epfd;
    std::unordered_map<int,Channel*> _channels;

public:
    //epoll_create1(EPOLL_CLOEXEC) = 「给我建一个 epoll 实例，
    //并且别让它在 exec 时漏给子进程」；它返回的 fd 是「登记簿的编号」，不是你任何一条连接。
    Poller():_epfd(::epoll_create1(EPOLL_CLOEXEC))//成功：epfd = 3（或 4、5…，内核分配的最小空闲 fd 号）
    {
        if(_epfd < 0)
        {
            std::perror("epoll_create1");
            std::abort();
        }
    }

    ~Poller()
    {
        ::close(_epfd);
    }

    Poller(const Poller&) = delete;
    Poller& operator = (const Poller&) = delete;

    //负责登记
    //把这个 Channel 想监控的事件登记到 epoll，并记住这个 fd 对应哪个 Channel 对象
    bool UpdateEvent(Channel* channel)
    {
        int fd = channel->Fd();

        epoll_event interest{};
        interest.data.fd = fd;
        interest.events = channel->Events();

        // 首次登记用 ADD，已登记的 fd 更新关注事件时用 MOD
        int op = EPOLL_CTL_ADD;
        if(_channels.count(fd) != 0)
            op = EPOLL_CTL_MOD;

        if (::epoll_ctl(_epfd, op, fd, &interest) < 0)
            return false;

        _channels[fd] = channel;
        return true;
    }

    //Poller 停止监控这个 Channel 对应的 fd。
    bool RemoveEvent(Channel* Channel)
    {
        int fd = Channel->Fd();

        if(::epoll_ctl(_epfd,EPOLL_CTL_DEL,fd,nullptr) < 0)
            return false;

        _channels.erase(fd);
        return true;
    }

    // 负责收报告、找对象
    //我登记的这些连接里，这一轮谁有事件了
    int Poll(std::vector<Channel*>* active, int timeout_ms)
    {
        active->clear();

        epoll_event ready[16];

        //等内核报告
        int n = ::epoll_wait(_epfd, ready, 16, timeout_ms);

        //每条报告处理一次
        for(int i = 0; i < n;i++)
        {
            Channel* channel = _channels.at(ready[i].data.fd);
            channel->SetREvents(ready[i].events);
            active->push_back(channel);
        }
        return n;
    }
};
