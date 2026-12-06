CXX ?= c++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -pthread
OPENSSL_PREFIX ?= $(firstword $(wildcard /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3))
comma := ,
CPPFLAGS += $(if $(OPENSSL_PREFIX),-I$(OPENSSL_PREFIX)/include)
LDFLAGS += $(if $(OPENSSL_PREFIX),-L$(OPENSSL_PREFIX)/lib -Wl$(comma)-rpath$(comma)$(OPENSSL_PREFIX)/lib)
LDLIBS += -lssl -lcrypto
CORE = listener.cpp proxy.cpp thread_pool.cpp network.cpp admin.cpp metrics.cpp http_parser.cpp http_io.cpp http_pool.cpp http_proxy.cpp http_log.cpp tls.cpp tls_proxy.cpp rate_limiter.cpp backend_health.cpp health_probe.cpp http_dispatch.cpp
SOURCES = main.cpp $(CORE)
.PHONY: all test clean
all: out/proxy
out/proxy: $(SOURCES) $(wildcard *.h)
	mkdir -p out
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SOURCES) $(LDFLAGS) $(LDLIBS) -o $@
out/exception_fixture: tests/exception_fixture.cpp $(CORE) $(wildcard *.h)
	mkdir -p out
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I. tests/exception_fixture.cpp $(CORE) $(LDFLAGS) $(LDLIBS) -o $@
out/http_parser_tests: tests/http_parser_tests.cpp http_parser.cpp http_parser.h
	mkdir -p out
	$(CXX) $(CXXFLAGS) -I. tests/http_parser_tests.cpp http_parser.cpp -o $@
out/tls_fixture: tests/tls_fixture.cpp tls.cpp network.cpp $(wildcard *.h)
	mkdir -p out
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I. tests/tls_fixture.cpp tls.cpp network.cpp $(LDFLAGS) $(LDLIBS) -o $@
out/rate_limiter_tests: tests/rate_limiter_tests.cpp rate_limiter.cpp metrics.cpp http_parser.cpp $(wildcard *.h)
	mkdir -p out
	$(CXX) $(CXXFLAGS) -I. tests/rate_limiter_tests.cpp rate_limiter.cpp metrics.cpp http_parser.cpp -o $@
out/backend_health_tests: tests/backend_health_tests.cpp backend_health.cpp http_pool.cpp metrics.cpp network.cpp $(wildcard *.h)
	mkdir -p out
	$(CXX) $(CXXFLAGS) -I. tests/backend_health_tests.cpp backend_health.cpp http_pool.cpp metrics.cpp network.cpp -o $@
test: out/proxy out/exception_fixture out/http_parser_tests out/tls_fixture out/rate_limiter_tests out/backend_health_tests
	./out/http_parser_tests
	./out/rate_limiter_tests
	./out/backend_health_tests
	python3 tests/integration.py --binary ./out/proxy --fault-binary ./out/exception_fixture
	python3 tests/http_integration.py --binary ./out/proxy
	python3 tests/tls_integration.py --binary ./out/proxy --tls-fixture ./out/tls_fixture
	python3 tests/rate_limit_integration.py --binary ./out/proxy
	python3 tests/failover_integration.py --binary ./out/proxy
	python3 tests/dispatch_integration.py --binary ./out/proxy
clean:
	rm -rf out
