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
#include <memory>
#include <iostream>
#include <mutex>
#include <thread>
#include <sys/eventfd.h>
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
    bool Create(bool nonblocking = false)
    {
        if(_sockfd != -1)
            return true;

        //ipv4 ,tcp接口 SOCK_STREAM：对应TCP有序传输
        //_sockfd = ::socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);

        int type = SOCK_STREAM;
        if(nonblocking)
            type |= SOCK_NONBLOCK;
        _sockfd = ::socket(AF_INET,type,IPPROTO_TCP);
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
        if(client_fd < 0 && errno != EINTR &&
            errno != EAGAIN &&  errno != EWOULDBLOCK)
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

        //等内核报告，如果最后一个参数是-1，那么没有内核事件就无限阻塞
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

//就是事件循环。它让一个线程持续做这件事：等事件发生 → 让对应的 Channel 处理 → 回来继续等。
class EventLoop
{
private:
    Poller _poller;
    using Functor = std::function<void()>;//给无参数、无返回值的函数起短名

    std::vector<Functor> _tasks;//存已经提交、等待执行的任务
    std::mutex _mutex; //互斥锁，保护上面的共享队列
    std::thread::id _thread_id = std::this_thread::get_id(); // 记住创建这个loop的线程

    int _event_fd;//用来通知EventLoop的fd
    Channel _event_channel;//记住这个fd关注什么事件、可读时调用谁

    //eventfd可读时，把内核里累计的计数器取出来
    void ReadEventfd()
    {
        std::uint64_t count = 0;
        ssize_t n;
        do
        {
            n = ::read(_event_fd,&count,sizeof(count));
        } while (n < 0 && errno == EINTR);

        if(n < 0 && errno == EAGAIN)
            return;//此时计数已经是0，本轮结束

        if(n < 0)
        {
            std::perror("read eventfd");
            std::abort();
        }
        std::cout << "eventfd 读到 " << count << std::endl;

    }
public:
    EventLoop()
        :_event_fd(::eventfd(0,EFD_NONBLOCK | EFD_CLOEXEC))//让Linux创建一个初值为0的通知计数器，然后把内核返回的文件描述符保存到 _event_fd。
        ,_event_channel(_event_fd)
    {
        if(_event_fd < 0)
        {
            std::perror("eventfd");
            std::abort();
        }
        _event_channel.SetReadCallback([this]()
        {
            ReadEventfd();
        });

        _event_channel.EnableRead();//先在channel里记下要关注可读
        if(!UpdateEvent(&_event_channel))//在通过poll登记到epoll
        {
            std::perror("epoll_ctl ADD eventfd");
            std::abort();
        }
    }

    ~EventLoop()
    {
        RemoveEvent(&_event_channel);//fd还有效时，先撤销监控
        ::close(_event_fd);//再归还fd
    }


    //告诉内核谁要start,  要关注谁
    bool UpdateEvent(Channel* channel)
    {
        return _poller.UpdateEvent(channel);
    }

    //取消关注哪个fd
    bool RemoveEvent(Channel* channel)
    {
        return _poller.RemoveEvent(channel);
    }

    //让服务器持续做两件事：等就绪，等到了就发
    void Start()
    {
        std::vector<Channel*> active;

        while(true)
        {
            int n = _poller.Poll(&active,-1);
            if(n < 0)
            {
                if(errno == EINTR)
                    continue;

                std::perror("epoll_wait");
                return;
            }

            for(Channel* channel : active)
            {
                channel->HandleEvent();
            }
            RunAllTask();//本轮Channel全处理完，再执行排好的任务
        }
    }

    //提交一个任务，函数先保存起来，调用者可以继续往下走
    void QueueInLoop(const Functor& cb)
    {
        {
            //std::unique_lock 是 std::mutex 的 RAII 包装器（<mutex>）：构造时加锁、析构时自动解锁
            std::unique_lock<std::mutex> lock(_mutex);//操作共享队列前先加锁
            _tasks.push_back(cb);//把这份任务存到队尾
        } //离开这个作用域，先解锁
        WeakUpEventFd();//再通知EventLoop处理已入队的任务
    }

    //判断现在执行这行代码的线程，是不是创建这个loop的线程
    bool IsInLoop()const
    {
        return _thread_id == std::this_thread::get_id();
    }

    //让这份任务再当前EventLoop所属的线程里执行
    void RunInLoop(const Functor& cb)
    {
        if(IsInLoop())
        {
            cb(); //已经在loop线程，直接执行传进来的函数
            return; //函数已经执行完，结束本次RunInLoop调用
        }

        QueueInLoop(cb);//其他线程调用，把任务交给loop稍后执行
    }

    //取走本轮已经排好的任务，逐个执行
    void RunAllTask()
    {
        std::vector<Functor> local; //本轮由当前线程执行的任务

        {
            std::unique_lock<std::mutex> lock(_mutex);
            _tasks.swap(local);//整批取走，共享队列变空
        }//执行任务前解锁

        for(auto& task : local)
        {
            task();   //到这一行才真正执行函数体
        }
    }

    //往eventfd写入1，让监听它的EventLoop收到可读通知
    void WeakUpEventFd()
    {
        const std::uint64_t one = 1;
        ssize_t n;

        do
        {
            n = ::write(_event_fd,&one,sizeof(one));
        } while (n < 0 && errno == EINTR);//被信号打断就重试

        if(n < 0 && errno != EAGAIN)
        {
            std::perror("write eventfd");
            std::abort();
        }
    }


};


//负责接收新客户端
class Acceptor
{
private:
    using AcceptCallback = std::function<void(int)>;

    Socket _socket;//持有监听fd，负责监听和Accept()
    EventLoop* _loop;//指向main已经创建的循环事件，用它登记和撤销监控
    Channel _channel;//代表这个监听fd,保存可读时调用HandleRead()
    AcceptCallback _accept_callback;//保存上层提供的函数，接到新fd后调用
    bool _registered = false;

    //_socket 准备成监听 socket
    static int CreateServer(Socket& socket,std::uint16_t port)
    {
        if(!socket.Create(true) || !socket.Bind("127.0.0.1",port)
            || !socket.Listen())
            return -1;
        return socket.Fd();
    }

    // 真正接走一个新连接
    void HandleRead()
    {
        int fd = _socket.Accept();
        if(fd < 0)
            return;
        if(_accept_callback)
            _accept_callback(fd);
        else
            ::close(fd);
    }

public:
    Acceptor(EventLoop* loop,std::uint16_t port)
        :_loop(loop)
        ,_channel(CreateServer(_socket,port))
    {
        _channel.SetReadCallback([this]()
        {
            HandleRead();
        });
    }

    //告诉Accpetor，接到新连接后交给谁
    void SetAcceptCallback(const AcceptCallback& cb)
    {
        _accept_callback = cb;
    }

    //把监听fd登记到事件循环
    bool Listen()
    {
        if(_registered)
            return true;
        if(_channel.Fd() < 0 || !_accept_callback)
            return false;

        _channel.EnableRead();
        _registered = _loop->UpdateEvent(&_channel);
        return _registered;
    }

    ~Acceptor()
    {
        if(_registered)
            _loop->RemoveEvent(&_channel);
    }
};


class Connection; //声明该类
//shared_ptr:共享智能指针，它让多个地方可以共同持有同一个对象。
//只要还有一份 shared_ptr 持有它，对象就继续存在；最后一份释放时，对象会自动析构。
using PtrConnection = std::shared_ptr<Connection>;

//客户端连进来以后，谁负责把这条连接保留下来，记住fd，并且保存它没处理完的数据
class Connection : public
std::enable_shared_from_this<Connection>
{
private:
    //收到数据时，把当前连接和它输入缓冲区一起交给业务函数
    using MessageCallback = std::function<void(const PtrConnection&,Buffer*)>;
    MessageCallback _message_callback;

    std::uint64_t _conn_id;//保存我们自己的程序给这条连接分配的编号
    EventLoop* _loop;//指向main创建的事件循环，登记和移除这个fd时都用它
    Socket _socket;//接管这个客户端的通信fd，最后由它关闭fd
    Channel _channel;//记住同一个通信fd，可读时调用这条连接的HandleRead()
    Buffer _in_buffer;//输入缓冲区，存这个客户端发来、我们还没处理的字节
    Buffer _out_buffer;//输出缓冲区，留给后面保存准备发给这个客户端的字节
    bool _registered = false;//刚接入时还没登记到epoll，登记成功后才改为true
    bool _peer_eof = false;//客户端是否已经发送结束，最后一批回包还可能需要发给它


    //这条连接用完了：先让epoll停止监控，再关闭通信fd
    void ReleaseSocket()
    {
        if(_registered)//只有登记过的Channel才需要移除
        {
            if(!_loop->RemoveEvent(&_channel))//趁fd还开着，用原来的fd撤销监控
                std::perror("epoll_ctl DEL");//移除失败时，打印系统给出的原因
            _registered = false;//下次再走到这里时，不会重复撤销监控
        }
        _socket.Close();//关闭fd并把Socket里的fd置为-1，重复调用Close()也是安全的
    }

    //这个客户端的通信fd可读了：把数据直接写到它自己的输入缓冲区
    void HandleRead()
    {
        const std::size_t limit = 1024;//这一轮最多读1024个字节
        _in_buffer.EnsureWriteSpace(limit);//先留出连续的写入空间，此时写下标还没有前进
        ssize_t n = _socket.NonBlockRecv(_in_buffer.WritePosition(),limit);//从当前写下标开始存，n是实际读到的字节数或错误码-1

        if(n > 0)//情况一：确实读到了数据
        {
            _in_buffer.MoveWriteOffset(static_cast<std::size_t>(n));//比如只读到3字节，写下标就只往后移3格
            std::cout << "连接 " << Id() << " 本次读到 " << n
                      << " 字节，缓冲区现有 " << _in_buffer.ReadAbleSize()
                      << " 字节" << std::endl;//前面还没处理的字节也算在当前可读长度里

            if(_message_callback)
                _message_callback(shared_from_this(),&_in_buffer);//谁收到的，就把谁和它的数据传进去
            return;//这一轮读完，回到EventLoop，其他就绪的连接也可以继续处理
        }

        if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;//情况二：这次暂时没字节可读，保留fd，继续等下次通知

        //对端结束了发送，但仍可接收回显。输出还有字节时，留着fd继续写。
        if(n == 0 && _out_buffer.ReadAbleSize() != 0)
        {
            _peer_eof = true;//记住这个EOF，最后一批字节发完后再关闭
            _channel.DisableRead();//EOF会持续可读，这里停止等读，保留之前打开的写关注
            UpdateInterest();//把新的关注项同步给epoll
            return;
        }

        if(n < 0)//其他读取错误，EINTR已经在Socket::Recv里重试了
            std::perror("recv");
        ReleaseSocket();//读出错，或对端已结束发送且输出已空，可以关fd了
    }

    //把Channel里最新的读写关注同步给epoll
    void UpdateInterest()
    {
        if(!_loop->UpdateEvent(&_channel))
        {
            std::perror("epoll_ctl MOD");
            ReleaseSocket();//更新失败，这条连接无法继续按预期接收事件
        }
    }

    // 内核报告这个通信fd可写，尝试发送当前连接积累的输出
    void HandleWrite()
    {
        if (!_registered || !_channel.WriteAble())
            return;  // 同一轮先执行的读回调，有可能已经关闭了连接

        const auto pending = _out_buffer.ReadAbleSize();  // 当前排队等发送的字节数
        const ssize_t n = _socket.NonBlockSend(_out_buffer.ReadPosition(), pending);

        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;  // 这次暂时发不出去，读游标留在原处，下轮重试

        if (n <= 0)
        {
            if (n < 0)
                std::perror("send");
            ReleaseSocket();
            return;
        }

        _out_buffer.MoveReadOffset(static_cast<std::size_t>(n));  // 只消费实际发送的n字节

        if (_out_buffer.ReadAbleSize() != 0)
            return;  // 还有数据，保留写关注

        if (_peer_eof)
        {
            ReleaseSocket();  // 对端已结束发送，最后的回包也已交给内核
            return;
        }

        _channel.DisableWrite();  // 队列已经空了，停止等可写
        UpdateInterest();         // 保留读关注，继续等客户端的下一条消息
    }
public:
    //用Accept()刚刚返回的通信fd构造一条连接，并记下可读时要执行的回调
    Connection(EventLoop* loop,std::uint64_t conn_id,int sockfd)
        :_conn_id(conn_id)//程序分配的编号，例如第一个客户端是1
        ,_loop(loop)//以后用这个EventLoop监控这条连接
        ,_socket(sockfd)//由Socket持有通信fd
        ,_channel(sockfd)//Channel记住相同的fd，用来把事件分发给对应的回调
    {
        _channel.SetReadCallback([this]() { HandleRead(); });//this指当前连接，可读时用的就是它自己的_in_buffer
        _channel.SetWriteCallback([this]() { HandleWrite(); });//通信fd可写时，从这条连接的输出缓冲区继续发
    }

    //把这条连接的通信fd登记给EventLoop，成功返回true
    bool Established()
    {
        if(_registered)
            return true;//之前已经登记成功了，直接沿用这次登记
        if(_socket.Fd() < 0)//已经关闭的连接不能再拿原来的Channel去登记
        {
            errno = EBADF;//让调用方知道失败原因是fd无效
            return false;
        }
        _channel.EnableRead();//先在Channel上记下：我关心读事件
        _registered = _loop->UpdateEvent(&_channel);//再让Poller把这个fd和关注的事件登记到epoll
        return _registered;//只有登记成功，接入回调才把连接放进表里
    }

    //对象销毁时也要收尾，避免Poller继续保存这个Channel的地址
    ~Connection()
    {
        ReleaseSocket();//如果之前已因EOF关过fd，这里可以安全地再调用一次
    }

    //返回程序分配的连接编号
    std::uint64_t Id() const
    {
        return _conn_id;//用这个编号做连接表的键
    }

    //返回通信fd
    int Fd()
    {
        return _socket.Fd();//返回Socket当前持有的fd，关闭后是-1
    }

    //上层告诉这条链接：以后收到数据，就执行cb
    void SetMessageCallback(const MessageCallback& cb)
    {
        _message_callback = cb;//先保存，等HandleRead读到时在调用
    }

    //把这次要发的len个字节，追加到当前连接字节的输出缓冲区
    void Send(const char* data,std::size_t len)
    {
        if(len == 0 || _socket.Fd() < 0)
            return;//空数据无需排队，已经关闭的fd也不能再登记写关注
        _out_buffer.EnsureWriteSpace(len);//先准备连续的写入空间
        std::copy_n(data,len,_out_buffer.WritePosition());//从data起复制len个字节
        _out_buffer.MoveWriteOffset(len);//这len个字节现在可以取出来发送

        std::cout << "连接 " << Id() << " 待发送 "
                  << _out_buffer.ReadAbleSize() << " 字节" << std::endl;

        if(!_channel.WriteAble())
        {
            _channel.EnableWrite();//告诉Channel：现在有数据等着发
            UpdateInterest();//告诉内核:这个通信fd可写时请通知我
        }
    }
};
