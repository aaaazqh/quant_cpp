/**
 * @file tcp_socket.cpp
 * @brief TCP套接字实现
 * @details 实现TCP套接字的连接、数据发送和接收功能
 */

#include "tcp_socket.h"

namespace Common {
  /**
   * @brief 创建并连接TCP套接字
   * 
   * @param ip IP地址
   * @param iface 网络接口
   * @param port 端口号
   * @param is_listening 是否为监听模式
   * @return 套接字文件描述符，失败时返回负值
   */
  auto TCPSocket::connect(const std::string &ip, const std::string &iface, int port, bool is_listening) -> int {
    // 注意：对于FIFOSequencer，需要设置needs_so_timestamp=true
    const SocketCfg socket_cfg{ip, iface, port, false, is_listening, true};
    socket_fd_ = createSocket(logger_, socket_cfg);

    socket_attrib_.sin_addr.s_addr = INADDR_ANY;
    socket_attrib_.sin_port = htons(port);
    socket_attrib_.sin_family = AF_INET;

    return socket_fd_;
  }

  /**
   * @brief 发送和接收数据
   * 
   * @details 发送缓冲区中的数据，并检查是否有新数据可读。
   *          如果有新数据，则调用回调函数处理。
   *          该函数使用非阻塞方式进行数据收发。
   * 
   * @return 如果接收到数据返回true，否则返回false
   */
  auto TCPSocket::sendAndRecv() noexcept -> bool {
    char ctrl[CMSG_SPACE(sizeof(struct timeval))];
    auto cmsg = reinterpret_cast<struct cmsghdr *>(&ctrl);

    iovec iov{inbound_data_.data() + next_rcv_valid_index_, TCPBufferSize - next_rcv_valid_index_};
    msghdr msg{&socket_attrib_, sizeof(socket_attrib_), &iov, 1, ctrl, sizeof(ctrl), 0};

    // 非阻塞方式读取可用数据
    const auto read_size = recvmsg(socket_fd_, &msg, MSG_DONTWAIT);
    if (read_size > 0) {
      next_rcv_valid_index_ += read_size;

      Nanos kernel_time = 0;
      timeval time_kernel;
      if (cmsg->cmsg_level == SOL_SOCKET &&
          cmsg->cmsg_type == SCM_TIMESTAMP &&
          cmsg->cmsg_len == CMSG_LEN(sizeof(time_kernel))) {
        memcpy(&time_kernel, CMSG_DATA(cmsg), sizeof(time_kernel));
        kernel_time = time_kernel.tv_sec * NANOS_TO_SECS + time_kernel.tv_usec * NANOS_TO_MICROS; // 将时间戳转换为纳秒
      }

      const auto user_time = getCurrentNanos();

      logger_.log("%:% %() % read socket:% len:% utime:% ktime:% diff:%\n", __FILE__, __LINE__, __FUNCTION__,
                  Common::getCurrentTimeStr(&time_str_), socket_fd_, next_rcv_valid_index_, user_time, kernel_time, (user_time - kernel_time));
      recv_callback_(this, kernel_time);
    }

    if (next_send_valid_index_ > 0) {
      // 非阻塞方式发送数据
      const auto n = ::send(socket_fd_, outbound_data_.data(), next_send_valid_index_, MSG_DONTWAIT | MSG_NOSIGNAL);
      logger_.log("%:% %() % send socket:% len:%\n", __FILE__, __LINE__, __FUNCTION__, Common::getCurrentTimeStr(&time_str_), socket_fd_, n);
    }
    next_send_valid_index_ = 0;

    return (read_size > 0);
  }

  /**
   * @brief 将数据写入发送缓冲区
   * 
   * @param data 要发送的数据指针
   * @param len 数据长度（字节）
   */
  auto TCPSocket::send(const void *data, size_t len) noexcept -> void {
    memcpy(outbound_data_.data() + next_send_valid_index_, data, len);
    next_send_valid_index_ += len;
  }
}
