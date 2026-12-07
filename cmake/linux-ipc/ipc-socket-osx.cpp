#include "ipc-socket-osx.hpp"

#include <errno.h>
#include <poll.h>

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
	this->name_req = name + "-req";
	this->name_rep = name + "-rep";

	fd_write = -1;
	fd_read_b = -1;
	fd_read_nb = -1;
	const int probe_fd = open(name_req.c_str(), O_WRONLY | O_NONBLOCK);
	if (probe_fd < 0)
		throw std::runtime_error("IPC server is not accepting requests");
	close(probe_fd);
	connected = true;
}

os::apple::socket_osx::~socket_osx() {}

void os::apple::socket_osx::clean_file_descriptors()
{
	if (fd_write > 0)
		close(fd_write);

	if (fd_read_b > 0)
		close(fd_read_b);

	if (fd_read_nb > 0)
		close(fd_read_nb);

	remove(name_req.c_str());
	remove(name_rep.c_str());
}

uint32_t os::apple::socket_osx::read(char *buffer, size_t buffer_length, bool is_blocking, SocketType t)
{
	int file_descriptor = open(t == REQUEST ? name_req.c_str() : name_rep.c_str(), O_RDWR | O_NONBLOCK);
	if (file_descriptor < 0)
		return (uint32_t)os::error::Error;

	size_t offset = 0;
	bool complete = false;
	while (offset < buffer_length) {
		struct pollfd pfd;
		pfd.fd = file_descriptor;
		pfd.events = POLLIN;
		pfd.revents = 0;

		int poll_result = poll(&pfd, 1, 10000);
		if (poll_result < 0 && errno == EINTR)
			continue;
		if (poll_result <= 0)
			break;

		ssize_t ret = ::read(file_descriptor, buffer + offset, buffer_length - offset);
		if (ret > 0) {
			offset += (size_t)ret;
			continue;
		}
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			continue;
		break;
	}

	complete = offset == buffer_length;
	close(file_descriptor);
	return (uint32_t)(complete ? os::error::Success : os::error::Error);
}

uint32_t os::apple::socket_osx::write(const char *buffer, size_t buffer_length, SocketType t)
{
	os::error err = os::error::Error;
	long ret = 0;
	int sizeChunks = 8 * 1024; // 8KB
	std::string typePipe = t == REQUEST ? "client" : "server";

	if (fd_write > 0)
		close(fd_write);

	fd_write = open(t == REQUEST ? name_req.c_str() : name_rep.c_str(), O_WRONLY | O_DSYNC);
	if (fd_write < 0) {
		goto end;
	}

	if (buffer_length <= sizeChunks) {
		ret = ::write(fd_write, buffer, buffer_length);
	} else {
		int size_wrote = 0;
		while (size_wrote < buffer_length) {
			if (fd_write < 0)
				fd_write = open(t == REQUEST ? name_req.c_str() : name_rep.c_str(), O_WRONLY | O_DSYNC);

			bool end = (buffer_length - size_wrote) <= sizeChunks;
			size_t size_to_write = end ? buffer_length - size_wrote : sizeChunks;
			ret = ::write(fd_write, buffer + size_wrote, size_to_write);
			if (ret < 0)
				break;
			size_wrote += size_to_write;
			close(fd_write);
			fd_write = -1;
		}
	}

	if (ret < 0) {
		goto end;
	}
	err = os::error::Success;

end:
	return (uint32_t)err;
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
