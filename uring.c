#include "common.h"
#include <liburing.h>

typedef void (*ev_cb)(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);

struct cb_ctx {
  ev_cb cb;
  void *ud;
  struct io_uring *ring;
};

struct conn {
  int conn_fd;
  int file_fd;
  char req[MAX_REQ_BUF];
  size_t req_offset;
  char headers[512];
  size_t headers_len, headers_offset;
  char buf[IO_BUF];
  size_t buf_len, buf_offset;
  int file_eof;
};

static int listen_fd;

static struct io_uring_sqe *sqe_with_cb(struct io_uring *ring, ev_cb cb, void *ud) {
  struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
  if (!sqe) {
    io_uring_submit(ring);
    sqe = io_uring_get_sqe(ring);
  }
  struct cb_ctx *ctx = malloc(sizeof(*ctx));
  ctx->cb = cb;
  ctx->ud = ud;
  ctx->ring = ring;
  io_uring_sqe_set_data(sqe, ctx);
  return sqe;
}

static void on_close(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);
static void start_response(struct io_uring *ring, struct conn *c);
static void on_write_headers(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);
static void on_read_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);
static void on_write_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);

static void on_recv(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->req_offset += (size_t)cqe->res;
  if (memmem(c->req, c->req_offset, "\r\n\r\n", 4))
    start_response(ring, c);
  else if (c->req_offset >= sizeof(c->req))
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
  else
    io_uring_prep_recv(sqe_with_cb(ring, on_recv, c),
                       c->conn_fd, c->req + c->req_offset,
                       sizeof(c->req) - c->req_offset, 0);
}

static void on_accept(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  if (!(cqe->flags & IORING_CQE_F_MORE))
    io_uring_prep_multishot_accept(sqe_with_cb(ring, on_accept, NULL),
                                   listen_fd, NULL, NULL, 0);

  if (cqe->res < 0) return;

  struct conn *c = calloc(1, sizeof(*c));
  c->conn_fd = cqe->res;
  c->file_fd = -1;
  io_uring_prep_recv(sqe_with_cb(ring, on_recv, c),
                     c->conn_fd, c->req, sizeof(c->req), 0);
}

static void on_close(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (c->file_fd >= 0) close(c->file_fd);
  free(c);
}

static void start_response(struct io_uring *ring, struct conn *c) {
  char path[1024];
  int rc = parse_http_get(c->req, c->req_offset, path, sizeof(path));

  if (rc < 0) {
    c->headers_len = build_404(c->headers, sizeof(c->headers));
    c->file_eof = 1;
  } else {
    char full[2048];
    snprintf(full, sizeof(full), "%s%s", DOCROOT, path);
    c->file_fd = open(full, O_RDONLY);
    if (c->file_fd < 0) {
      c->headers_len = build_404(c->headers, sizeof(c->headers));
      c->file_eof = 1;
    } else {
      c->headers_len = build_ok_headers(c->headers, sizeof(c->headers), mime_for(path));
    }
  }

  io_uring_prep_send(sqe_with_cb(ring, on_write_headers, c),
                     c->conn_fd, c->headers, c->headers_len, 0);
}

static void on_write_headers(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->headers_offset += (size_t)cqe->res;
  if (c->headers_offset < c->headers_len) {
    io_uring_prep_send(sqe_with_cb(ring, on_write_headers, c),
                       c->conn_fd, c->headers + c->headers_offset,
                       c->headers_len - c->headers_offset, 0);
    return;
  }
  if (c->file_eof) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }
  io_uring_prep_read(sqe_with_cb(ring, on_read_file, c),
                     c->file_fd, c->buf, sizeof(c->buf), -1);
}

static void on_read_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->buf_len = (size_t)cqe->res;
  c->buf_offset = 0;
  io_uring_prep_send(sqe_with_cb(ring, on_write_file, c),
                     c->conn_fd, c->buf, c->buf_len, 0);
}

static void on_write_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->buf_offset += (size_t)cqe->res;
  if (c->buf_offset < c->buf_len) {
    io_uring_prep_send(sqe_with_cb(ring, on_write_file, c),
                       c->conn_fd, c->buf + c->buf_offset,
                       c->buf_len - c->buf_offset, 0);
    return;
  }
  io_uring_prep_read(sqe_with_cb(ring, on_read_file, c),
                     c->file_fd, c->buf, sizeof(c->buf), -1);
}

int main(int argc, char **argv) {
  uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 8080;
  listen_fd = listen_socket(port);

  struct io_uring ring;
  if (io_uring_queue_init(256, &ring, 0) < 0) {
    perror("queue_init");
    return 1;
  }
  fprintf(stderr, "uring server on :%u\n", port);

  io_uring_prep_multishot_accept(sqe_with_cb(&ring, on_accept, NULL),
                                 listen_fd, NULL, NULL, 0);

  for (;;) {
    io_uring_submit_and_wait(&ring, 1);

    struct io_uring_cqe *cqe;
    unsigned head, count = 0;
    io_uring_for_each_cqe(&ring, head, cqe) {
      struct cb_ctx *ctx = io_uring_cqe_get_data(cqe);
      ctx->cb(ctx->ring, cqe, ctx->ud);
      if (!(cqe->flags & IORING_CQE_F_MORE)) free(ctx);
      count++;
    }
    io_uring_cq_advance(&ring, count);
  }
}
