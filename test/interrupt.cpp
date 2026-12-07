#include "netstring_protocol.hpp"
#include "prime_server.hpp"
#include "testing/testing.hpp"

#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>

using namespace prime_server;

namespace {
// use these to manipulate flow control
std::mutex mutex;
std::condition_variable condition;

class testable_client_t : public netstring_client_t {
public:
  using netstring_client_t::batch_size;
  using netstring_client_t::netstring_client_t;
};

// this has to catch an interrupt or we'll wait forever
class testable_worker_t : public worker_t {
public:
  using worker_t::worker_t;

protected:
  virtual void handle_interrupt(bool force_check) override {
    std::unique_lock<std::mutex> lock(mutex);
    condition.notify_one();
    condition.wait(lock);
    // I dont like doing this but... with pub sub delivery isnt gauranteed so its best to wait around
    std::this_thread::sleep_for(std::chrono::seconds(1));
    try {
      worker_t::handle_interrupt(force_check);
    } catch (...) { condition.notify_one(); }
  }
};

worker_t::result_t
busy_work(const std::list<zmq::message_t>&, void*, worker_t::interrupt_function_t&) {
  while (true) {}
}

void test_early() {
  zmq::context_t context;

  // server
  std::thread server(std::bind(&netstring_server_t::serve,
                               netstring_server_t(context, "tcp://127.0.0.1:15703",
                                                  "inproc://test_early_proxy_upstream",
                                                  "inproc://test_early_results",
                                                  "inproc://test_early_interrupt", false)));
  server.detach();

  // load balancer
  std::thread proxy(
      std::bind(&proxy_t::forward, proxy_t(context, "inproc://test_early_proxy_upstream",
                                           "inproc://test_early_proxy_downstream")));
  proxy.detach();

  // busy worker
  std::thread worker(std::bind(&testable_worker_t::work,
                               testable_worker_t(context, "inproc://test_early_proxy_downstream",
                                                 "inproc://dev_null", "inproc://test_early_results",
                                                 "inproc://test_early_interrupt", busy_work)));
  worker.detach();

  // we want a client that is very fickle, we need the client to send a request and then bail right
  // away before clients always work in batch mode which is to say they send n requests and then wait
  // for n responses. to trick the client into hanging up without a response we've made it so that the
  // act of making a request sets the expected number of responses to 0. this will skip the loop that
  // tries to collect n responses because it thinks it needs 0
  std::string request = netstring_entity_t::to_string("nei, will i noed");
  testable_client_t* client = new testable_client_t(
      context, "tcp://127.0.0.1:15703",
      [&request, &client]() {
        client->batch_size = 0;
        return std::make_pair(static_cast<const void*>(request.c_str()), request.size());
      },
      [](const void*, size_t) { return false; }, 1);
  client->batch();

  // wait for job, disconnect, wait for cancel
  std::unique_lock<std::mutex> lock(mutex);
  condition.wait(lock);
  delete client;
  condition.notify_one();
  condition.wait(lock);
}

void test_loop() {
  zmq::context_t context;

  // server
  std::thread server(std::bind(&netstring_server_t::serve,
                               netstring_server_t(context, "tcp://127.0.0.1:15704",
                                                  "inproc://test_loop_proxy_upstream",
                                                  "inproc://test_loop_results",
                                                  "inproc://test_loop_interrupt", false)));
  server.detach();

  // we want a client that is very fickle, we need the client to send a request and then bail right
  // away clients always work in batch mode which is to say they send n requests and then wait for n
  // responses. to trick the client into hanging up without a response we've made it so that the act
  // of making a request sets the expected number of responses to 0. this will skip the loop that
  // tries to collect n responses because it thinks it needs 0
  std::string request = netstring_entity_t::to_string("nei, will i noed");
  testable_client_t* client;
  client = new testable_client_t(
      context, "tcp://127.0.0.1:15704",
      [&request, &client]() {
        client->batch_size = 0;
        return std::make_pair(static_cast<const void*>(request.c_str()), request.size());
      },
      [](const void*, size_t) { return false; }, 1);
  client->batch();

  // load balancer
  std::thread proxy(
      std::bind(&proxy_t::forward, proxy_t(context, "inproc://test_loop_proxy_upstream",
                                           "inproc://test_loop_proxy_downstream")));
  proxy.detach();

  // busy worker
  std::thread worker(
      std::bind(&worker_t::work,
                worker_t(context, "inproc://test_loop_proxy_downstream", "inproc://dev_null",
                         "inproc://test_loop_results", "inproc://test_loop_interrupt",
                         [](const std::list<zmq::message_t>&, void*,
                            worker_t::interrupt_function_t& interrupt) -> worker_t::result_t {
                           condition.notify_one();
                           while (true) {
                             try {
                               interrupt();
                             } catch (...) { condition.notify_one(); }
                           }
                         })));
  worker.detach();

  // wait for notify of working, send the cancel, wait for cancel
  std::unique_lock<std::mutex> lock(mutex);
  condition.wait(lock);
  delete client;
  condition.wait(lock);
}

void test_timeout() {
  zmq::context_t context;

  // server
  std::thread server(std::bind(&netstring_server_t::serve,
                               netstring_server_t(context, "tcp://127.0.0.1:15705",
                                                  "inproc://test_timeout_proxy_upstream",
                                                  "inproc://test_timeout_results",
                                                  "inproc://test_timeout_interrupt", false,
                                                  DEFAULT_MAX_REQUEST_SIZE, 1)));
  server.detach();

  // load balancer
  std::thread proxy(
      std::bind(&proxy_t::forward, proxy_t(context, "inproc://test_timeout_proxy_upstream",
                                           "inproc://test_timeout_proxy_downstream")));
  proxy.detach();

  // busy worker
  std::thread worker(
      std::bind(&worker_t::work, worker_t(context, "inproc://test_timeout_proxy_downstream",
                                          "inproc://dev_null", "inproc://test_timeout_results",
                                          "inproc://test_timeout_interrupt", busy_work)));
  worker.detach();

  std::string request = netstring_entity_t::to_string("wart uf mi");
  testable_client_t client(
      context, "tcp://127.0.0.1:15705",
      [&request]() {
        return std::make_pair(static_cast<const void*>(request.c_str()), request.size());
      },
      [](const void* data, size_t size) {
        auto response = netstring_entity_t::from_string(static_cast<const char*>(data), size);
        if (response.body.substr(0, 7) != "TIMEOUT")
          throw std::runtime_error("Expected TIMEOUT response!");
        return false;
      },
      1);
  client.batch();
}

void test_stale_enqueued() {
  zmq::context_t context;

  // server
  std::thread server(std::bind(&netstring_server_t::serve,
                               netstring_server_t(context, "tcp://127.0.0.1:15710",
                                                  "inproc://test_stale_proxy_upstream",
                                                  "inproc://test_stale_results",
                                                  "inproc://test_stale_interrupt", false)));
  server.detach();

  // load balancer
  std::thread proxy(
      std::bind(&proxy_t::forward, proxy_t(context, "inproc://test_stale_proxy_upstream",
                                                    "inproc://test_stale_proxy_downstream")));
  proxy.detach();

  // echo worker
  std::thread worker(
      std::bind(&worker_t::work,
                worker_t(context, "inproc://test_stale_proxy_downstream", "inproc://dev_null",
                         "inproc://test_stale_results", "inproc://test_stale_interrupt",
                         [](const std::list<zmq::message_t>& job, void*,
                            worker_t::interrupt_function_t&) -> worker_t::result_t {
                           auto request = netstring_entity_t::from_string(
                               static_cast<const char*>(job.front().data()), job.front().size());
                           worker_t::result_t result{false, {}, {}};
                           result.messages.emplace_back(netstring_entity_t::to_string(request.body));
                           return result;
                         })));
  worker.detach();

  // subscribe to interrupt publications from the server
  zmq::socket_t sub(context, ZMQ_SUB);
  sub.setsockopt(ZMQ_SUBSCRIBE, "", 0);
  sub.connect("inproc://test_stale_interrupt");

  // client: do 3 requests/responses cycles and then hang up
  zmq::socket_t* client = new zmq::socket_t(context, ZMQ_STREAM);
  client->connect("tcp://127.0.0.1:15710");
  client->recv_all(0);
  uint8_t identity[256];
  size_t identity_size = sizeof(identity);
  client->getsockopt(ZMQ_IDENTITY, identity, &identity_size);
  std::string request = netstring_entity_t::to_string("ping");

  for (int i = 0; i < 3; ++i) {
    client->send(identity, identity_size, ZMQ_SNDMORE);
    client->send(request.data(), request.size(), 0);
    client->recv_all(0);
  }
  delete client;

  // wait for 0 interrupts to be published
  size_t interrupts = 0;
  zmq::pollitem_t item = {sub, 0, ZMQ_POLLIN, 0};
  while (zmq::poll(&item, 1, 200) > 0)
    interrupts += sub.recv_all(ZMQ_DONTWAIT).size();
  if (interrupts != 0)
    throw std::runtime_error("expected 0 interrupts after closing a finished session, got " +
                             std::to_string(interrupts));
}

} // namespace

int main() {
  // make this whole thing bail if it doesnt finish fast
  testing::set_timeout(60);

  testing::suite suite("interrupt");

  suite.test(TEST_CASE(test_early));

  suite.test(TEST_CASE(test_loop));

  suite.test(TEST_CASE(test_timeout));

  suite.test(TEST_CASE(test_stale_enqueued));

  return suite.tear_down();
}
