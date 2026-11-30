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
