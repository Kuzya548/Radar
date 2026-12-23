#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <iostream>
#include <string>
#include <vector>
#include <chrono>
#include <mutex>
#include <thread>

const int port = 49500;
const int max_packet_size = 1024;
const std::string packet_prefix = "ITTOP|1|";

struct Packet {
	std::string type;
	std::string sender_id;
	std::string nickname;
	std::string message;
};

struct User {
	std::string id;
	std::string nickname;
	std::string ip;
	std::chrono::steady_clock::time_point last_seen;
};

std::string my_id;
std::string my_nickname;
std::vector<User> users;
bool running = true;
std::mutex users_mutex;
std::mutex running_mutex;
std::mutex console_mutex;

bool is_running() {
	std::lock_guard<std::mutex> lock(running_mutex);
	return running;
}

void print(const std::string& text) {
	std::lock_guard<std::mutex> lock(console_mutex);
	std::cout << text << std::endl;
}

// В консоли Windows 10 читаем UTF-16. В пакетах и файлах используем UTF-8.
class Console {
private:
	UINT old_output = GetConsoleOutputCP();

public:
	Console() {
		if (old_output) SetConsoleOutputCP(CP_UTF8);
	}

	~Console() {
		if (old_output) SetConsoleOutputCP(old_output);
	}

	static bool read_line(std::string& line) {
		HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
		DWORD mode;
		if (!GetConsoleMode(input, &mode))
			return static_cast<bool>(std::getline(std::cin, line));

		std::cout.flush();
		std::wstring wide;
		wchar_t buffer[512];
		do {
			DWORD count = 0;
			if (!ReadConsoleW(input, buffer, 512, &count, nullptr) || count == 0) return false;
			wide.append(buffer, count);
		} while (wide.back() != L'\n');

		wide.pop_back();
		if (!wide.empty() && wide.back() == L'\r') wide.pop_back();
		line.clear();
		if (wide.empty()) return true;
		int length = static_cast<int>(wide.size());
		int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
		if (bytes <= 0) return false;
		line.resize(bytes);
		return WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, line.data(), bytes,
			nullptr, nullptr) == bytes;
	}
};

class Winsock {
private:
	WSADATA info{};
	int error = WSAStartup(MAKEWORD(2, 2), &info);

public:
	Winsock() = default;
	Winsock(const Winsock&) = delete;
	Winsock& operator=(const Winsock&) = delete;

	~Winsock() {
		if (error == 0) WSACleanup();
	}

	bool is_ready() const {
		if (error != 0) std::cout << "ОШИБКА WSAStartup\tКод " << error << '\n';
		return error == 0;
	}
};

// Сокет принадлежит одному объекту и закрывается даже при ошибке настройки.
class Socket {
protected:
	SOCKET handle;
	explicit Socket(SOCKET value) : handle(value) {}

	~Socket() {
		if (handle != INVALID_SOCKET) closesocket(handle);
	}

	bool set_nonblocking() const {
		u_long mode = 1;
		return ioctlsocket(handle, FIONBIO, &mode) == 0;
	}

	// Короткое ожидание позволяет потокам регулярно проверять running.
	bool readable() const {
		fd_set pending;
		FD_ZERO(&pending);
		FD_SET(handle, &pending);
		timeval timeout{0, 200000};
		return select(0, &pending, nullptr, nullptr, &timeout) > 0;
	}

	bool writable() const {
		fd_set pending, errors;
		FD_ZERO(&pending);
		FD_SET(handle, &pending);
		errors = pending;
		timeval timeout{2, 0};
		int result = select(0, nullptr, &pending, &errors, &timeout);
		return result > 0 && FD_ISSET(handle, &pending) && !FD_ISSET(handle, &errors);
	}

	void print_error(const char* operation) const {
		int error = WSAGetLastError();
		std::cout << "ОШИБКА " << operation << "\tКод " << error << '\n';
		if (error == WSAEADDRINUSE)
			std::cout << "Порт занят. Для двух копий используйте ID с разными суффиксами, например 1205_1 и 1205_2.\n";
	}

public:
	Socket(const Socket&) = delete;
	Socket& operator=(const Socket&) = delete;
};

class UdpSocket : private Socket {
private:
	sockaddr_in broadcast_info{};
	bool ready = false;

public:
	explicit UdpSocket(const std::string& ip) : Socket(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) {
		if (handle == INVALID_SOCKET) {
			print_error("UDP socket");
			return;
		}
		broadcast_info.sin_family = AF_INET;
		broadcast_info.sin_port = htons(port);
		if (InetPtonA(AF_INET, ip.c_str(), &broadcast_info.sin_addr) != 1) {
			std::cout << "ОШИБКА\tНеверный IPv4-адрес рассылки\n";
			return;
		}

		BOOL enable = TRUE;
		const char* value = reinterpret_cast<const char*>(&enable);
		if (setsockopt(handle, SOL_SOCKET, SO_BROADCAST, value, sizeof(enable)) == SOCKET_ERROR) {
			print_error("SO_BROADCAST");
			return;
		}
		if (setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, value, sizeof(enable)) == SOCKET_ERROR) {
			print_error("SO_REUSEADDR");
			return;
		}
		if (!set_nonblocking()) {
			print_error("UDP FIONBIO");
			return;
		}

		sockaddr_in local_info{};
		local_info.sin_family = AF_INET;
		local_info.sin_port = htons(port);
		local_info.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(handle, reinterpret_cast<sockaddr*>(&local_info), sizeof(local_info)) == SOCKET_ERROR) {
			print_error("UDP bind");
			return;
		}

		std::cout << "UDP-порт " << port << "\tГОТОВО\n";
		ready = true;
	}

	bool is_ready() const {
		return ready;
	}

	bool send_packet(const std::string& data) const {
		int size = static_cast<int>(data.size());
		return sendto(handle, data.data(), size, 0,
			reinterpret_cast<const sockaddr*>(&broadcast_info), sizeof(broadcast_info)) == size;
	}

	bool receive_packet(std::string& data, std::string& ip) const {
		if (!readable()) return false;
		sockaddr_in sender_info{};
		int sender_size = sizeof(sender_info);
		char buffer[max_packet_size + 1];
		int received = recvfrom(handle, buffer, sizeof(buffer), 0,
			reinterpret_cast<sockaddr*>(&sender_info), &sender_size);
		if (received <= 0 || received > max_packet_size) return false;

		char sender_ip[INET_ADDRSTRLEN];
		if (!InetNtopA(AF_INET, &sender_info.sin_addr, sender_ip, sizeof(sender_ip))) return false;
		ip = sender_ip;
		data.assign(buffer, received);
		return true;
	}
};

class TcpServer : private Socket {
private:
	bool ready = false;

public:
	explicit TcpServer(int tcp_port) : Socket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
		if (handle == INVALID_SOCKET) {
			print_error("TCP socket");
			return;
		}
		if (!set_nonblocking()) {
			print_error("TCP FIONBIO");
			return;
		}

		sockaddr_in server_info{};
		server_info.sin_family = AF_INET;
		server_info.sin_port = htons(static_cast<unsigned short>(tcp_port));
		server_info.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(handle, reinterpret_cast<sockaddr*>(&server_info), sizeof(server_info)) == SOCKET_ERROR) {
			print_error("TCP bind");
			return;
		}
		if (listen(handle, SOMAXCONN) == SOCKET_ERROR) {
			print_error("TCP listen");
			return;
		}

		std::cout << "TCP-порт " << tcp_port << "\tГОТОВО\n";
		ready = true;
	}

	bool is_ready() const {
		return ready;
	}

	SOCKET accept_client() const {
		if (!readable()) return INVALID_SOCKET;
		return accept(handle, nullptr, nullptr);
	}
};

class TcpClient : private Socket {
public:
	TcpClient() : Socket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {}

	// В Winsock принятый сокет наследует неблокирующий режим сервера.
	explicit TcpClient(SOCKET connected_socket) : Socket(connected_socket) {}

	bool connect_to(const std::string& ip, int tcp_port) {
		if (handle == INVALID_SOCKET || !set_nonblocking()) return false;

		sockaddr_in server_info{};
		server_info.sin_family = AF_INET;
		server_info.sin_port = htons(static_cast<unsigned short>(tcp_port));
		if (InetPtonA(AF_INET, ip.c_str(), &server_info.sin_addr) != 1) return false;

		if (connect(handle, reinterpret_cast<sockaddr*>(&server_info), sizeof(server_info)) == 0)
			return true;
		if (WSAGetLastError() != WSAEWOULDBLOCK || !writable()) return false;
		int error = 0;
		int size = sizeof(error);
		return getsockopt(handle, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) == 0
			&& error == 0;
	}

	bool send_packet(const std::string& data) const {
		std::string line = data + '\n';
		std::size_t sent = 0;
		while (sent < line.size()) {
			int count = send(handle, line.data() + sent, static_cast<int>(line.size() - sent), 0);
			if (count == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK && writable()) continue;
			if (count <= 0) return false;
			sent += count;
		}
		return true;
	}

	bool receive_packet(std::string& data) const {
		auto start = std::chrono::steady_clock::now();
		char buffer[max_packet_size + 1];
		data.clear();
		while (is_running() && data.size() <= max_packet_size) {
			if (std::chrono::steady_clock::now() - start >= std::chrono::seconds(2)) return false;
			if (!readable()) continue;
			int received = recv(handle, buffer, static_cast<int>(sizeof(buffer) - data.size()), 0);
			if (received == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
			if (received <= 0) return false;

			data.append(buffer, received);
			std::size_t end = data.find('\n');
			if (end != std::string::npos) {
				data.resize(end);
				return true;
			}
		}
		return false;
	}
};

bool check_text(const std::string& text) {
	for (std::size_t i = 0; i < text.size(); ++i) {
		unsigned char symbol = text.at(i);
		if (symbol < 32 || symbol == 127) return false;
	}
	return true;
}

bool check_id(const std::string& sender_id) {
	std::size_t position = sender_id.find('_');
	std::string id = sender_id.substr(0, position);
	if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) return false;
	if (position == std::string::npos) return true;

	std::string number = sender_id.substr(position + 1);
	if (number.empty() || number.size() > 2 || number.at(0) == '0') return false;
	return number.find_first_not_of("0123456789") == std::string::npos;
}

bool check_nickname(const std::string& nickname) {
	if (nickname.find_first_not_of(' ') == std::string::npos) return false;
	if (nickname.find('|') != std::string::npos) return false;
	return check_text(nickname);
}

bool check_packet(const Packet& packet) {
	if (!check_id(packet.sender_id)) return false;
	if (!check_nickname(packet.nickname)) return false;

	if (packet.type == "MSG") return !packet.message.empty() && check_text(packet.message);
	if (packet.type == "HELLO" || packet.type == "BYE" || packet.type == "ACK")
		return packet.message.empty();

	return false;
}

std::string create_packet(const Packet& packet) {
	if (!check_packet(packet)) return "";

	std::string data = packet_prefix + packet.type + "|" + packet.sender_id + "|"
		+ packet.nickname + "|" + packet.message;
	if (data.size() > max_packet_size) return "";
	return data;
}

bool read_packet(const std::string& data, Packet& packet) {
	if (data.size() > max_packet_size) return false;
	if (data.find(packet_prefix) != 0) return false;

	std::size_t type_end = data.find('|', packet_prefix.size());
	if (type_end == std::string::npos) return false;
	std::size_t id_end = data.find('|', type_end + 1);
	if (id_end == std::string::npos) return false;
	std::size_t nickname_end = data.find('|', id_end + 1);
	if (nickname_end == std::string::npos) return false;

	Packet result;
	result.type = data.substr(packet_prefix.size(), type_end - packet_prefix.size());
	result.sender_id = data.substr(type_end + 1, id_end - type_end - 1);
	result.nickname = data.substr(id_end + 1, nickname_end - id_end - 1);

	result.message = data.substr(nickname_end + 1);
	if (!check_packet(result)) return false;

	packet = result;
	return true;
}

int get_tcp_port(const std::string& id) {
	std::size_t position = id.find('_');
	if (position == std::string::npos) return port;
	return port + std::stoi(id.substr(position + 1));
}

void update_user(const Packet& packet, const std::string& ip) {
	std::lock_guard<std::mutex> lock(users_mutex);
	auto now = std::chrono::steady_clock::now();

	for (std::size_t i = 0; i < users.size(); ++i) {
		if (users.at(i).id != packet.sender_id) continue;

		if (packet.type == "BYE") {
			users.erase(users.begin() + i);
		} else {
			users.at(i).nickname = packet.nickname;
			users.at(i).ip = ip;
			users.at(i).last_seen = now;
		}
		return;
	}

	if (packet.type == "HELLO")
		users.push_back({packet.sender_id, packet.nickname, ip, now});
}

void delete_inactive_users() {
	std::lock_guard<std::mutex> lock(users_mutex);
	auto now = std::chrono::steady_clock::now();
	for (std::size_t i = 0; i < users.size();) {
		if (now - users.at(i).last_seen > std::chrono::seconds(10))
			users.erase(users.begin() + i);
		else
			++i;
	}
}

std::string get_user_ip(const std::string& id) {
	std::lock_guard<std::mutex> lock(users_mutex);
	for (std::size_t i = 0; i < users.size(); ++i) {
		if (users.at(i).id == id) return users.at(i).ip;
	}
	return "";
}

bool show_users() {
	std::string list;
	{
		std::lock_guard<std::mutex> lock(users_mutex);
		for (std::size_t i = 0; i < users.size(); ++i) {
			const User& user = users.at(i);
			list += "\n" + user.id + "\t" + user.nickname + "\t" + user.ip;
		}
	}
	if (list.empty()) {
		print("Пока никого нет в сети.");
		return false;
	}
	print("ID\tИмя\tIP" + list);
	return true;
}

void udp_broadcaster(const UdpSocket* udp, const std::string& hello) {
	while (is_running()) {
		if (!udp->send_packet(hello)) print("ОШИБКА\tНе удалось отправить HELLO");

		for (int i = 0; i < 30 && is_running(); ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}
}

void udp_listener(const UdpSocket* udp) {
	std::string data, ip;
	Packet packet;

	while (is_running()) {
		delete_inactive_users();
		if (!udp->receive_packet(data, ip)) continue;
		if (!read_packet(data, packet)) continue;
		if (packet.sender_id == my_id) continue;
		if (packet.type != "HELLO" && packet.type != "BYE") continue;

		update_user(packet, ip);
	}
}

void tcp_server(const TcpServer* server) {
	std::string ack = create_packet({"ACK", my_id, my_nickname, ""});
	while (is_running()) {
		SOCKET connected_socket = server->accept_client();
		if (connected_socket == INVALID_SOCKET) continue;

		TcpClient client(connected_socket);
		std::string data;
		Packet packet;
		if (!client.receive_packet(data)) continue;
		if (!read_packet(data, packet) || packet.type != "MSG") continue;

		print("[" + packet.sender_id + " " + packet.nickname + "] " + packet.message);
		if (!client.send_packet(ack)) print("ОШИБКА\tНе удалось отправить ACK");
	}
}

void send_message() {
	if (!show_users()) return;

	std::string id, message;
	print("Введите ID получателя (Enter для отмены):");
	if (!Console::read_line(id) || id.empty()) return;
	if (get_user_ip(id).empty()) {
		print("Такого ID нет в списке.");
		return;
	}

	print("Введите сообщение (Enter для отмены):");
	if (!Console::read_line(message) || message.empty()) return;
	std::string data = create_packet({"MSG", my_id, my_nickname, message});
	if (data.empty()) {
		print("ОШИБКА\tПакет больше 1024 байт или в тексте есть управляющие символы.");
		return;
	}

	std::string ip = get_user_ip(id);
	if (ip.empty()) {
		print("Пользователь вышел из сети.");
		return;
	}

	TcpClient client;
	if (!client.connect_to(ip, get_tcp_port(id))) {
		print("ОШИБКА\tНе удалось подключиться к " + id);
		return;
	}
	if (!client.send_packet(data)) {
		print("ОШИБКА\tНе удалось отправить сообщение");
		return;
	}

	Packet answer;
	if (client.receive_packet(data) && read_packet(data, answer)
		&& answer.type == "ACK" && answer.sender_id == id)
		print("Доставлено " + id);
	else
		print("Доставка не подтверждена.");
}

void menu() {
	std::string choice;
	do {
		print("\n1. Список пользователей\n2. Отправить сообщение\n0. Выход\nВыберите действие:");
		if (!Console::read_line(choice) || choice == "/exit") return;
		if (choice == "1") show_users();
		else if (choice == "2") send_message();
		else if (choice != "0") print("Введите 1, 2 или 0.");
	} while (choice != "0");
}

int main() {
	Console console;
	const std::string broadcast_ip = "10.1.255.255";

	while (true) {
		std::cout << "Введите ваш ID: ";
		if (!Console::read_line(my_id)) return 0;
		if (check_id(my_id)) break;
		std::cout << "ОШИБКА\tВведите ID цифрами, например 1205. Для локального теста подойдёт 1205_1.\n";
	}

	while (true) {
		std::cout << "Введите ваш никнейм: ";
		if (!Console::read_line(my_nickname)) return 0;
		if (check_nickname(my_nickname)) break;
		std::cout << "ОШИБКА\tВведите непустое имя без символа |\n";
	}

	std::string hello = create_packet({"HELLO", my_id, my_nickname, ""});
	if (hello.empty()) {
		std::cout << "ОШИБКА\tСлишком длинный ID или никнейм\n";
		return 1;
	}

	Winsock winsock;
	if (!winsock.is_ready()) return 1;
	UdpSocket udp(broadcast_ip);
	if (!udp.is_ready()) return 1;
	TcpServer server(get_tcp_port(my_id));
	if (!server.is_ready()) return 1;

	std::cout << "Рассылка на " << broadcast_ip << std::endl;
	std::thread broadcaster(udp_broadcaster, &udp, hello);
	std::thread listener(udp_listener, &udp);
	std::thread receiver(tcp_server, &server);

	menu();

	{
		std::lock_guard<std::mutex> lock(running_mutex);
		running = false;
	}
	broadcaster.join();
	listener.join();
	receiver.join();

	if (!udp.send_packet(create_packet({"BYE", my_id, my_nickname, ""}))) {
		std::cout << "ОШИБКА\tНе удалось отправить BYE\n";
		return 1;
	}
	return 0;
}
