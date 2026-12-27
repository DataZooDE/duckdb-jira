// Stands between the extension and the mock, on a port of its own. Changes answers on their way, as a
// proxy can: the mock has no fault for that. Its address is new for each test, so what one test throttles
// slows down no other.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

// a copy of its own: the transport compiles httplib with other options
#undef CPPHTTPLIB_OPENSSL_SUPPORT
#define duckdb_httplib jira_test_httplib
#include "httplib.hpp"
#undef duckdb_httplib

class Between {
public:
	using Response = jira_test_httplib::Response;
	//! For the n-th answer (from 0) of a path.
	using Changer = std::function<void(const std::string &path, int n, Response &response)>;

	//! From now on. It keeps copies of what it needs: an answer that nobody waits for any more, as after an error, can
	//! still be on its way when a test sets the next one or ends.
	void Change(Changer changer) {
		std::lock_guard<std::mutex> guard(lock);
		change = std::move(changer);
	}

	//! What comes instead of the mock's answer.
	struct Fault {
		bool carried_out = false; //!< the mock got the request all the same
		bool drop = false;        //!< the connection closes
		int status = 200;
		std::string body;
		std::string type = "application/json";
		std::string retry_after;
	};
	//! Asked before each request, on the thread of its connection; true: `fault` it is. From now on, for all requests.
	using Breaker = std::function<bool(const std::string &method, const std::string &path, Fault &fault)>;
	void Break(Breaker breaker_p) {
		std::lock_guard<std::mutex> guard(lock);
		breaker = std::move(breaker_p);
	}

	explicit Between(const std::string &mock_p) : mock(mock_p) {
		server.new_task_queue = [] {
			return new jira_test_httplib::ThreadPool(64); // a kept connection holds a thread
		};
		server.set_payload_max_length(size_t(300) << 20);
		// the server would take a body with files apart and keep nothing of it: under another type it stays whole
		server.set_pre_routing_handler([](const jira_test_httplib::Request &request, Response &) {
			auto &headers = const_cast<jira_test_httplib::Request &>(request).headers;
			const auto type = headers.find("Content-Type");
			if (type != headers.end() && type->second.compare(0, 10, "multipart/") == 0) {
				headers.emplace("X-Real-Type", type->second);
				headers.erase(headers.find("Content-Type"));
				headers.emplace("Content-Type", "application/octet-stream");
			}
			return jira_test_httplib::Server::HandlerResponse::Unhandled;
		});
		const auto forward = [this](const jira_test_httplib::Request &request, Response &response) {
			Forward(request, response);
		};
		server.Get(".*", forward);
		server.Post(".*", forward);
		server.Put(".*", forward);
		server.Delete(".*", forward);
		port = server.bind_to_any_port("127.0.0.1");
		runner = std::thread([this] { server.listen_after_bind(); });
		server.wait_until_ready();
	}
	~Between() {
		server.stop();
		runner.join();
	}
	std::string Url() const {
		return "http://127.0.0.1:" + std::to_string(port);
	}

private:
	static void Drop(Response &response) {
		response.set_content_provider(4096, "application/json",
		                              [](size_t, size_t, jira_test_httplib::DataSink &) { return false; });
	}

	void Forward(const jira_test_httplib::Request &request, Response &response) {
		Breaker asked;
		{
			std::lock_guard<std::mutex> guard(lock);
			asked = breaker;
		}
		Fault fault;
		const bool broken = asked && asked(request.method, request.path, fault);
		if (!broken || fault.carried_out) {
			Pass(request, response);
		}
		if (!broken) {
			return;
		}
		if (fault.drop) {
			Drop(response);
			return;
		}
		response.status = fault.status;
		response.set_content(fault.body, fault.type);
		if (!fault.retry_after.empty()) {
			response.set_header("Retry-After", fault.retry_after);
		}
		std::lock_guard<std::mutex> guard(lock);
		if (!response.has_header("X-AACCOUNTID") && !account.empty()) { // Jira names the user in refusals, too
			response.set_header("X-AACCOUNTID", account);
		}
	}

	void Pass(const jira_test_httplib::Request &request, Response &response) {
		jira_test_httplib::Client client(mock);
		client.set_read_timeout(std::chrono::seconds(100));
		jira_test_httplib::Request sent;
		sent.method = request.method;
		sent.path = request.target;
		sent.headers = {{"Authorization", request.get_header_value("Authorization")},
		                {"Content-Type", request.get_header_value("X-Real-Type", "application/json")}};
		if (request.has_header("X-Atlassian-Token")) {
			sent.headers.emplace("X-Atlassian-Token", request.get_header_value("X-Atlassian-Token"));
		}
		sent.body = request.body;
		const auto answer = client.send(sent);
		if (!answer) { // the mock dropped the connection: so do we
			Drop(response);
			return;
		}
		response.status = answer->status;
		for (auto &header : answer->headers) {
			if (header.first != "Content-Length" && header.first != "Connection" && header.first != "Content-Type" &&
			    header.first != "Date" && header.first != "Server") {
				response.set_header(header.first, header.second);
			}
		}
		response.set_content(answer->body, answer->get_header_value("Content-Type"));
		std::lock_guard<std::mutex> guard(lock);
		if (answer->has_header("X-AACCOUNTID")) {
			account = answer->get_header_value("X-AACCOUNTID");
		}
		const auto n = seen[request.path]++;
		if (change) {
			change(request.path, n, response);
		}
	}

	const std::string mock;
	jira_test_httplib::Server server;
	int port = 0;
	std::thread runner;
	std::mutex lock;
	std::map<std::string, int> seen;
	Changer change;
	Breaker breaker;
	std::string account; //!< whom the mock named last
};
