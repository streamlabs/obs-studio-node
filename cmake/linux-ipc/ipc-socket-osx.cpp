#include "ipc-socket-osx.hpp"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <chrono>

namespace {

void ignore_sigpipe()
{
	static const bool ignored = [] {
		signal(SIGPIPE, SIG_IGN);
		return true;
	}();
	(void)ignored;
}

void close_fd(int &fd)
{
	if (fd >= 0)
		close(fd);
	fd = -1;
}


constexpr char handshake_byte = 0x53;
constexpr int handshake_timeout_ms = 1000;

void clear_nonblocking(int fd)
{
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}

int open_reply_writer(const std::string &path)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(handshake_timeout_ms);
	for (;;) {
		int fd = open(path.c_str(), O_WRONLY | O_NONBLOCK);
		if (fd >= 0) {
			clear_nonblocking(fd);
			return fd;
		}
		if (errno != ENXIO || std::chrono::steady_clock::now() >= deadline)
			return -1;
		usleep(1000);
	}
}

bool write_exact(int fd, const char *buffer, size_t buffer_length)
{
	size_t offset = 0;
	while (offset < buffer_length) {
		ssize_t written = ::write(fd, buffer + offset, buffer_length - offset);
		if (written > 0) {
			offset += (size_t)written;
			continue;
		}
		if (written < 0 && errno == EINTR)
			continue;
		return false;
	}
	return true;
}

} // namespace

std::unique_ptr<os::apple::socket_osx> os::apple::socket_osx::create(os::create_only_t, const std::string &name)
{
	return std::make_unique<os::apple::socket_osx>(os::create_only, name);
}

std::unique_ptr<os::apple::socket_osx> os::apple::socket_osx::create(os::open_only_t, const std::string &name)
{
	return std::make_unique<os::apple::socket_osx>(os::open_only, name);
}

os::apple::socket_osx::socket_osx(os::create_only_t, const std::string name)
{
	ignore_sigpipe();
	this->name_req = name + "-req";
	this->name_rep = name + "-rep";

	remove(name_req.c_str());
	if (mkfifo(name_req.c_str(), S_IRUSR | S_IWUSR) < 0)
		throw std::exception((const std::exception &)"Could not create request pipe");

	remove(name_rep.c_str());
	if (mkfifo(name_rep.c_str(), S_IRUSR | S_IWUSR) < 0)
		throw std::exception((const std::exception &)"Could not create reply pipe");

	fd_write = -1;
	fd_read_b = -1;
	fd_read_nb = -1;
	created = true;
}

os::apple::socket_osx::socket_osx(os::open_only_t, const std::string name)
{
	ignore_sigpipe();
	this->name_req = name + "-req";
	this->name_rep = name + "-rep";
	fd_write = -1;
	fd_read_b = -1;
	fd_read_nb = -1;

	// Opening the request writer fails with ENXIO until the server has opened
	// its reader. Keep the descriptor open for the lifetime of the connection;
	// this both frames large writes correctly and lets either peer observe a
	// close instead of keeping the FIFO alive through a self-owned writer.
	fd_write = open(name_req.c_str(), O_WRONLY | O_NONBLOCK);
	if (fd_write < 0)
		throw std::runtime_error("IPC server is not accepting requests");
	clear_nonblocking(fd_write);

	// Open the reply reader without blocking, then wait briefly for the server's
	// handshake byte. A blocking FIFO open could otherwise wait forever if the
	// server exits after accepting the request writer but before opening replies.
	fd_read_b = open(name_rep.c_str(), O_RDONLY | O_NONBLOCK);
	if (fd_read_b < 0) {
		close_fd(fd_write);
		throw std::runtime_error("IPC server is not accepting replies");
	}

	struct pollfd handshake_pfd;
	handshake_pfd.fd = fd_read_b;
	handshake_pfd.events = POLLIN;
	handshake_pfd.revents = 0;
	int handshake_result;
	do {
		handshake_result = poll(&handshake_pfd, 1, handshake_timeout_ms);
	} while (handshake_result < 0 && errno == EINTR);

	char received_handshake = 0;
	ssize_t handshake_size = handshake_result > 0 && (handshake_pfd.revents & POLLIN)
		? ::read(fd_read_b, &received_handshake, 1)
		: 0;
	if (handshake_size != 1 || received_handshake != handshake_byte) {
		close_fd(fd_read_b);
		close_fd(fd_write);
		throw std::runtime_error("IPC server did not complete the reply handshake");
	}
	clear_nonblocking(fd_read_b);

	connected = true;
}

os::apple::socket_osx::~socket_osx()
{
	close_fd(fd_write);
	close_fd(fd_read_b);
	close_fd(fd_read_nb);
}

void os::apple::socket_osx::clean_file_descriptors()
{
	close_fd(fd_write);
	close_fd(fd_read_b);
	close_fd(fd_read_nb);

	remove(name_req.c_str());
	remove(name_rep.c_str());
}

uint32_t os::apple::socket_osx::read(char *buffer, size_t buffer_length, bool is_blocking, SocketType t)
{
	if (fd_read_b < 0) {
		const char *path = t == REQUEST ? name_req.c_str() : name_rep.c_str();
		fd_read_b = open(path, O_RDONLY);
		if (fd_read_b < 0)
			return (uint32_t)os::error::Error;

		// On the server, completing the request-reader open means a client has
		// connected. Open the reply writer while that client is still in its
		// constructor, establishing a persistent bidirectional FIFO pair.
		if (created && t == REQUEST && fd_write < 0) {
			fd_write = open_reply_writer(name_rep);
			if (fd_write < 0 || !write_exact(fd_write, &handshake_byte, 1)) {
				close_fd(fd_write);
				close_fd(fd_read_b);
				connected = false;
				return (uint32_t)os::error::Error;
			}
		}
	}

	size_t offset = 0;
	while (offset < buffer_length) {
		struct pollfd pfd;
		pfd.fd = fd_read_b;
		pfd.events = POLLIN;
		pfd.revents = 0;

		int poll_result = poll(&pfd, 1, is_blocking ? -1 : 10000);
		if (poll_result < 0 && errno == EINTR)
			continue;
		if (poll_result <= 0)
			break;

		if (pfd.revents & POLLNVAL)
			break;

		ssize_t ret = ::read(fd_read_b, buffer + offset, buffer_length - offset);
		if (ret > 0) {
			offset += (size_t)ret;
			continue;
		}
		if (ret == 0) {
			connected = false;
			break;
		}
		if (ret < 0 && errno == EINTR)
			continue;
		break;
	}

	return (uint32_t)(offset == buffer_length ? os::error::Success : os::error::Error);
}

uint32_t os::apple::socket_osx::write(const char *buffer, size_t buffer_length, SocketType t)
{
	// The server never owns the request direction. A temporary writer is used
	// only by teardown code that wakes a worker blocked in the request reader.
	if (created && t == REQUEST) {
		int wake_fd = open(name_req.c_str(), O_WRONLY | O_NONBLOCK);
		if (wake_fd < 0)
			return (uint32_t)os::error::Error;
		bool success = write_exact(wake_fd, buffer, buffer_length);
		close(wake_fd);
		return (uint32_t)(success ? os::error::Success : os::error::Error);
	}

	if (fd_write < 0) {
		const char *path = t == REQUEST ? name_req.c_str() : name_rep.c_str();
		fd_write = open(path, O_WRONLY);
		if (fd_write < 0) {
			connected = false;
			return (uint32_t)os::error::Error;
		}
	}

	if (!write_exact(fd_write, buffer, buffer_length)) {
		connected = false;
		return (uint32_t)os::error::Error;
	}
	return (uint32_t)os::error::Success;
}

bool os::apple::socket_osx::is_created()
{
	return created;
}

bool os::apple::socket_osx::is_connected()
{
	return connected;
}

void os::apple::socket_osx::set_connected(bool is_connected)
{
	connected = is_connected;
}

void os::apple::socket_osx::handle_accept_callback(os::error code, size_t length)
{
	if (code == os::error::Connected || code == os::error::Success) {
		set_connected(true);
	} else {
		set_connected(false);
	}
}

os::error os::apple::socket_osx::accept(std::shared_ptr<os::async_op> &op, os::async_op_cb_t cb)
{
	if (!is_created()) {
		return os::error::Error;
	}

	std::shared_ptr<os::apple::async_request> ar = std::static_pointer_cast<os::apple::async_request>(op);

	if (!ar) {
		ar = std::make_shared<os::apple::async_request>();
		op = std::static_pointer_cast<os::async_op>(ar);
	}

	ar->set_callback(cb);
	ar->set_system_callback(std::bind(&os::apple::socket_osx::handle_accept_callback, this, std::placeholders::_1, std::placeholders::_2));
	ar->set_sem(NULL);
	connected = true;

	os::error ec = os::error::Connected;

	if (ec != os::error::Pending && ec != os::error::Connected) {
		ar->call_callback(ec, 0);
		ar->cancel();

	} else {
		ar->set_valid(true);
		if (ec == os::error::Connected) {
			ar->call_callback(ec, 0);
		}
	}
	return ec;
}
