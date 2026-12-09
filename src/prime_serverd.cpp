#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <list>
#include <unordered_set>
#include <stdexcept>
#include <string>
#include <thread>

// netstrings are far easier to work with but http is a more interesting use-case
// so we just do everthing using the http protocol here
#include "http_protocol.hpp"
#include "prime_server.hpp"
using namespace prime_server;
#include "logging/logging.hpp"

int main(int argc, char** argv) {

  if (argc < 2) {
    logging::ERROR(
        "Usage: " + std::string(argv[0]) +
        " num_requests|server_listen_endpoint concurrency [drain_seconds] [/health_check_endpoint]");
    return 1;
  }

  // number of jobs to do or server endpoint
  size_t requests = 0, prime_start = 0, prime_end = 0;
  // address for both server and client (* is invalid for clients they need a real address)
  std::string server_endpoint = "tcp://127.0.0.1:8001";
  if (std::string(argv[1]).find("://") != std::string::npos)
    server_endpoint = argv[1];
  else {
    std::string argv1(argv[1]);
    prime_start = std::stoul(argv1.substr(0, argv1.find(',')));
    prime_end = std::stoul(argv1.substr(argv1.find(',') + 1));
    prime_start += !(prime_start % 2);
    prime_start = std::max(prime_start, size_t{3});
    prime_end -= !(prime_end % 2);
    if (prime_start >= prime_end) {
      logging::ERROR("provide a valid range of numbers to test for prime");
      return 1;
    }
    requests = (prime_end - prime_start)/2 + 1;
  }

  // number of workers to use at each stage
  size_t worker_concurrency = 1;
  if (argc > 2)
    worker_concurrency = std::stoul(argv[2]);

  // setup the signal handler to gracefully shutdown when requested with sigterm
  quiesce(argc > 3 ? std::stoul(argv[3]) : 28);

  // default to no health check, if one is provided its just the path and the canned response is OK
  http_server_t::health_check_matcher_t health_check_matcher{};
  std::string health_check_response;
  if (argc > 4) {
    health_check_matcher = [&argv](const http_request_t& r) -> bool { return r.path == argv[4]; };
    // TODO: make this configurable
    health_check_response = http_response_t{200, "OK"}.to_string();
  }

  // inproc:// works within one process; use tcp:// to split components across machines or processes
  // on linux ipc:// is a faster alternative to tcp for multiprocess mode, windows doesn't support it
  zmq::context_t context;
  std::string result_endpoint = "inproc://result_endpoint";
  std::string request_interrupt = "inproc://request_interrupt";
  std::string parse_proxy_endpoint = "inproc://parse_proxy_endpoint";
  std::string compute_proxy_endpoint = "inproc://compute_proxy_endpoint";

  // server
  std::thread server_thread = std::thread(
      std::bind(&http_server_t::serve,
                http_server_t(context, server_endpoint, parse_proxy_endpoint + "_upstream",
                              result_endpoint, request_interrupt, requests == 0,
                              DEFAULT_MAX_REQUEST_SIZE, DEFAULT_REQUEST_TIMEOUT, health_check_matcher,
                              health_check_response)));

  // load balancer for parsing
  std::thread parse_proxy(
      std::bind(&proxy_t::forward, proxy_t(context, parse_proxy_endpoint + "_upstream",
                                           parse_proxy_endpoint + "_downstream")));
  // request parsers
  std::list<std::thread> parse_worker_threads;
  for (size_t i = 0; i < worker_concurrency; ++i) {
    parse_worker_threads.emplace_back(std::bind(
        &worker_t::work,
        worker_t(
            context, parse_proxy_endpoint + "_downstream", compute_proxy_endpoint + "_upstream",
            result_endpoint, request_interrupt,
            [](const std::list<zmq::message_t>& job, void* request_info,
               worker_t::interrupt_function_t&) {
              // request should look like
              /// is_prime?possible_prime=SOME_NUMBER
              try {
                auto request =
                    http_request_t::from_string(static_cast<const char*>(job.front().data()),
                                                job.front().size());
                query_t::const_iterator prime_str;
                size_t possible_prime;
                // get
                if (request.method == method_t::GET) {
                  if (request.path != "/is_prime" ||
                      (prime_str = request.query.find("possible_prime")) == request.query.cend() ||
                      prime_str->second.size() != 1)
                    throw std::runtime_error(
                        "GET requests should look like: 'is_prime?possible_prime=SOME_NUMBER'");
                  else
                    possible_prime = std::stoul(prime_str->second.front());
                } // post
                else if (request.method == method_t::POST) {
                  try {
                    if (request.body.empty())
                      throw;
                    possible_prime = std::stoul(request.body);
                  } catch (...) {
                    throw std::runtime_error(
                        "POST requests should have a path of 'is_prime' and a body with 'SOME_NUMBER'");
                  }
                } // not supported
                else {
                  throw std::runtime_error("Only GET and POST requests supported");
                }

                worker_t::result_t result{true, {}, {}};
                result.messages.emplace_back(static_cast<const char*>(
                                                 static_cast<const void*>(&possible_prime)),
                                             sizeof(size_t));
                return result;
              } catch (const std::exception& e) {
                worker_t::result_t result{false, {}, {}};
                http_response_t response(400, "Bad Request", e.what());
                response.from_info(*static_cast<http_request_info_t*>(request_info));
                result.messages.emplace_back(response.to_string());
                return result;
              }
            })));
  }

  // load balancer for prime computation
  std::thread compute_proxy(
      std::bind(&proxy_t::forward, proxy_t(context, compute_proxy_endpoint + "_upstream",
                                           compute_proxy_endpoint + "_downstream")));

  // prime computers
  std::list<std::thread> compute_worker_threads;
  for (size_t i = 0; i < worker_concurrency; ++i) {
    compute_worker_threads.emplace_back(
        std::bind(&worker_t::work,
                  worker_t(context, compute_proxy_endpoint + "_downstream", "inproc://dev_null",
                           result_endpoint, request_interrupt,
                           [](const std::list<zmq::message_t>& job, void* request_info,
                              worker_t::interrupt_function_t&) {
                             // check if its prime
                             size_t prime = *static_cast<const size_t*>(job.front().data());
                             size_t divisor = 2;
                             size_t high = prime;
                             while (divisor < high) {
                               if (prime % divisor == 0)
                                 break;
                               high = prime / divisor;
                               ++divisor;
                             }

                             // if it was prime send it back unmolested, else send back sentinel value meaning not prime
                             if (divisor < high)
                               prime = static_cast<size_t>(-1);
                             http_response_t response(200, "OK", std::to_string(prime));
                             response.from_info(*static_cast<http_request_info_t*>(request_info));
                             worker_t::result_t result{false, {}, {}};
                             result.messages.emplace_back(response.to_string());
                             return result;
                           })));
  }

  // make a client in process and quit when its batch is done
  // listen for requests from some other client indefinitely
  if (requests > 0) {
    // batch mode: detach everything, client.batch() is the blocking call
    server_thread.detach();
    parse_proxy.detach();
    for (auto& t : parse_worker_threads) t.detach();
    compute_proxy.detach();
    for (auto& t : compute_worker_threads) t.detach();

    // sometimes you miss getting results back because the sub socket
    // on the server hasnt yet connected with pub sockets on the workers
    // std::this_thread::sleep_for(std::chrono::seconds(1));

    // client makes requests and gets back responses in a batch fashion
    size_t produced_requests = 0, collected_results = 0;
    std::string request;
    std::unordered_set<size_t> primes;
    primes.reserve(static_cast<size_t>(std::ceil(prime_end / std::log(prime_end) - prime_start / std::log(prime_start))));
    prime_start -= 2;
    http_client_t client(
        context, server_endpoint,
        [&request, requests, &prime_start,&produced_requests]() {
          // blank request means we are done
          if (produced_requests++ < requests)
            request = http_request_t::to_string(method_t::GET,
                                                "/is_prime?possible_prime=" +
                                                    std::to_string(prime_start += 2));
          else
            request.clear();
          return std::make_pair(static_cast<const void*>(request.c_str()), request.size());
        },
        [requests, &primes, &collected_results](const void* message, size_t length) {
          // get the result and tell if there is more or not
          std::string response_str(static_cast<const char*>(message), length);
          try {
            size_t number = std::stoul(response_str.substr(response_str.rfind('\n')));
            if (number != static_cast<size_t>(-1))
              primes.insert(number);
          } catch (...) { logging::ERROR("Responded with: " + response_str); }
          return ++collected_results < requests;
        });
    // request and receive
    client.batch();
    // show primes
    // for(const auto& prime : primes)
    //  std::cout << prime << " | ";
    std::cout << primes.size() << " primes found" <<std::endl;

  } // daemon mode: wait for all the threads to get a shutdown signal and exit, then main can clean up whatever its allocated
  else {
    server_thread.join();
    for (auto& t : parse_worker_threads) t.join();
    for (auto& t : compute_worker_threads) t.join();
    parse_proxy.join();
    compute_proxy.join();
  }

  return EXIT_SUCCESS;
}
