#include "../source/server.hpp"
#include <chrono>
#include <iostream>
#include <thread>


void OnMessage(const PtrConnection& conn,Buffer* input)
{
    const auto len = input->ReadAbleSize();//这次有多少字节等着处理
    conn->Send(input->ReadPosition(),len);//原样复制到这条连接自己的输出缓冲区
    input->MoveReadOffset(len);//复制完成，再把输入的读下标往后移动
}

//11B：每条连接把自己的输入交给OnMessage，再由写回调把输出发回原来的客户端
int main()
{
    EventLoop loop;//同一个循环既等新连接，也等已经接入的客户端发数据
    std::uint64_t next_id = 0;//每接入一个客户端就加1，第一条连接的编号是1
    std::unordered_map<std::uint64_t,PtrConnection> connections;//连接编号 -> 持有这个Connection的智能指针
    Acceptor acceptor(&loop,19095);//在本机19095端口接收新连接

    //fd由Acceptor::HandleRead()里的Accept()返回；引用捕获让每次接入都用同一个loop、编号和连接表
    acceptor.SetAcceptCallback([&loop, &next_id, &connections](int fd)
    {
        auto conn = std::make_shared<Connection>(&loop, ++next_id, fd);//新对象接管fd，并保存这条连接的编号
        conn->SetMessageCallback(OnMessage);
        if(!conn->Established())//先把通信fd登记给EventLoop，以后发来数据才能触发HandleRead()
        {
            std::perror("epoll_ctl ADD");//登记失败，打印原因
            return;//退出本次接入回调，局部conn释放，Socket也随之关闭
        }
        connections.emplace(conn->Id(),conn);//表里留一份智能指针，回调结束后这条连接还活着

        std::cout << "接入 id=" << conn->Id()
                  << " fd=" << conn->Fd()
                  << " 已保存=" << connections.size() << std::endl;//打印这条连接的编号、通信fd和表里现有的对象数

        const auto id = conn->Id();//拿到本次编号

        loop.RunInLoop([id]()
        {
            std::cout << "执行任务,连接 id =" << id << std::endl;
        });

        std::cout << "接入回调结束,连接id = " << id << std::endl;
    });

    if(!acceptor.Listen())//把监听fd也登记到同一个EventLoop
        return 1;//监听准备失败，结束程序

    std::cout << "等待客户端连接" << std::endl;//看到这句话就可以在另一个终端用nc连进来

    //main线程也是创建并运行这个EventLoop的线程
    std::cout <<"EventLoop线程= " << std::this_thread::get_id()<<std::endl;

    //先写好要提交的任务：执行时，打印真正执行它的线程编号
    auto cb = []()
    {
        std::cout << "执行任务的线程 = "<< std::this_thread::get_id()<<std::endl;
    };
    std::thread worker([&loop,cb]()
    {
        //测试时稍微等一下，让主线程有时间进入Poll()
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::cout << "提交任务的线程 = " << std::this_thread::get_id() << std::endl;
        loop.RunInLoop(cb);
    });
    loop.Start();
    worker.join();//如果Start()返回，等worker结束后再离开main
    return 1;
}
