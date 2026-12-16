#pragma once
// HTTPS downloads through WinHTTP (the Python app's urllib calls: http_get_json, the Chocolatey
// search). Proxies set in Windows are used. Tests swap the fetcher for a table of canned answers.
#include <chrono>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::http {

struct Error : std::runtime_error {
    int status = 0;   // HTTP status, 0 when the request didn't get that far
    Error(const std::string& what, int code) : std::runtime_error(what), status(code) {}
};

// The body of a GET (status 200 only). Throws Error.
std::string get(const std::string& url, const std::vector<std::string>& headers = {},
                std::chrono::milliseconds timeout = std::chrono::seconds(30));

// http_get_json: the first URL that answers with JSON. Throws std::runtime_error naming the last error.
Json get_json(const std::vector<std::string>& urls, std::chrono::milliseconds timeout = std::chrono::seconds(30));

// Tests: answer every request from this function instead of the network (nullptr restores it).
using Fetcher = std::function<std::string(const std::string& url)>;
void set_fetcher(Fetcher f);

}  // namespace orbit::http
