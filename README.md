# HTTP File Server (Three I/O Models)
Implement a simple HTTP file server using three classic Linux I/O models:
1. Synchronous (Thread-Per-Request)
2. epoll (Event-Driven)
3. io_uring (Async I/O)

## Environment
- OS: Linux / WSL2
- Compiler: clang
- Dependency: liburing

## Build
```bash
./build.sh
