#!/bin/bash

# 编译三种服务端程序
echo "Compiling synchronous server..."
clang sync.c -o sync_server -pthread

echo "Compiling epoll server..."
clang epoll.c -o epoll_server

echo "Compiling io_uring server..."
clang uring.c -o uring_server -luring

echo "All build done!"
