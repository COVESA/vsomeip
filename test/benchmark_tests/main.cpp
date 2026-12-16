// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <benchmark/benchmark.h>

#include <iostream>
#include <memory>
#include <streambuf>

#ifdef USE_DLT
#include <dlt/dlt.h>
#endif

namespace {

class discarding_streambuf : public std::streambuf {
protected:
    std::streamsize xsputn(const char*, std::streamsize _n) override { return _n; }
    int_type overflow(int_type _c) override { return traits_type::not_eof(_c); }
};

} // namespace

int main(int _argc, char** _argv) {
#ifdef USE_DLT
    dlt_set_resend_timeout_atexit(0);
#endif
    benchmark::Initialize(&_argc, _argv);
    if (benchmark::ReportUnrecognizedArguments(_argc, _argv)) {
        return 1;
    }

    // vsomeip logs to std::cout, i.e. into the output of the benchmarks, and some benchmarks log in every iteration.
    // Discard that output instead of switching logging off, so that the benchmarks still build their log messages,
    // as in production, and report to the original buffer of std::cout instead. Decouple the standard streams from
    // stdio first, as the tracing benchmarks do: in libstdc++, doing that later would replace the buffers.
    std::ios_base::sync_with_stdio(false);
    std::ostream output(std::cout.rdbuf());
    discarding_streambuf discard;
    std::cout.rdbuf(&discard);

    std::unique_ptr<benchmark::BenchmarkReporter> reporter(benchmark::CreateDefaultDisplayReporter());
    reporter->SetOutputStream(&output);
    benchmark::RunSpecifiedBenchmarks(reporter.get());
    benchmark::Shutdown();

    std::cout.rdbuf(output.rdbuf());
    return 0;
}
