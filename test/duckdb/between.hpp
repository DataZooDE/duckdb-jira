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

	explicit Between(const std::string &mock_p) : mock(mock_p) {
		server.new_task_queue = [] {
			return new jira_test_httplib::ThreadPool(64); // a kept connection holds a thread
		};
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
	void Forward(const jira_test_httplib::Request &request, Response &response) {
		jira_test_httplib::Client client(mock);
		client.set_read_timeout(std::chrono::seconds(100));
		jira_test_httplib::Request sent;
		sent.method = request.method;
		sent.path = request.target;
		sent.headers = {{"Authorization", request.get_header_value("Authorization")},
		                {"Content-Type", "application/json"}};
		sent.body = request.body;
		const auto answer = client.send(sent);
		if (!answer) { // the mock dropped the connection: so do we
			response.set_content_provider(4096, "application/json",
			                              [](size_t, size_t, jira_test_httplib::DataSink &) { return false; });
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
};
