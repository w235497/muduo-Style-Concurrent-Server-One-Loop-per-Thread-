#pragma once

#include <cassert>
#include <cstdint>
#include <vector>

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

    char* Begin()//返回底层存储区第一个字节的地址
    {
        return _buffer.data();
    }

    char* WritePosition()///返回下一次写入的起始地址
    {
        return Begin() + _writer_idx;
    }

    std::uint64_t ReadAbleSize()//返回已经写好、尚未读走的字节数
    {
        return  _writer_idx - _reader_idx;
    }

    std::uint64_t TailIdleSize() //返回从当前写下标到存储区末尾还能连续写多少字节
    {
        return _buffer.size() - _writer_idx;
    }

    void MoveWriteOffset(std::uint64_t len)//调用当前已经写好的len字节，且len不能超过尾部空闲空间，它把写下标向后移len
    {
        assert(len <= TailIdleSize());
        _writer_idx += len;
    }
};
