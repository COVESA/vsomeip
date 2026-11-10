# vSomeIP - Run Network-Tests locally

The network-tests can be run on your laptop using the Docker Compose setup designed for Zuul.
This page will guide you to accomplish that goal.

* [Prerequisites](#prerequisites)
* [Main steps](#main-steps)
* [FAQ](#faq)

## Prerequisites

1. Up-to-date clone of vsomeip, checked out on master or on a branch recently created from it.
2. Recent Docker version with Compose plugin installed

    Check Docker version with docker info, must be at least 23.x.y or 24.x.y, otherwise follow the official instructions to install a newer version: <https://docs.docker.com/engine/install/ubuntu/>

    ```bash
    $ docker info
    Client: Docker Engine - Community
    Version:    24.0.2
    (...)
    ```

    Check if the Docker Compose plugin is installed with docker compose version. If the command fails, follow the official instructions to rectify your Docker installation: <https://docs.docker.com/engine/install/ubuntu/>

    ```bash
    $ docker compose version
    Docker Compose version v2.18.1
    ```

## Main steps

1. Set the sanitizer or valgrind type you'd like to use (use sanitizer LEAK if you don't know or care which one gets used)

    **Syntax sanitizers**

    ```bash
    export SANITIZER_TYPE=<ADDRESS | LEAK | THREAD | UNDEFINED>
    ```

    **Example**

    ```bash
    export SANITIZER_TYPE=LEAK
    ```

    **Syntax valgrinds**

    ```bash
    export VALGRIND_TYPE=<massif | memcheck>
    ```

    **Example**

    ```bash
    export VALGRIND_TYPE=memcheck
    ```

    **NOTES**

    **Sanitizers** and **Valgrinds** are not compatible with each other, so it's not possible to use them simultaneously.
    To avoid running the tests with both tools set one of them as empty. When using valgrind, make sure the type is specified in lowercase as shown in the examples.

    **Example**

    ```bash
    export SANITIZER_TYPE=''
    export VALGRIND_TYPE=memcheck
    ```

2. Create the containers (you must be inside the vsomeip repo to run this step). This will first build the Docker image used by both that contains everything needed to build and run the network-tests (CMake, GCC, Boost, etc.)

    ```bash
    docker compose --project-directory zuul/network-tests build
    ```

3. Start the containers (same as above, you must be inside the repo directory). This will build vsomeip-lib and then run
   the network-tests. The optional `--scale slave=N` parameter will spool up `N` instances of the slave container,
   allowing for the parallelization of test cases that require one.

    ```bash
    docker compose --project-directory zuul/network-tests up --scale slave=N
    ```

## FAQ

**Question**: I get a strange CMake error when I start the containers

This occurs if you have recently rebuilt vsomeip-lib outside the Docker Compose setup.
It can also occur when rebuilding vsomeip-lib after pulling new changes from upstream.

You can fix it by removing the build directory located inside the repo directory.

**Question**: I'd like to run only a subset of the network-tests

Locate the CMakePresets.json file and add a "filter" entry inside the preset named ci-network-tests below "execution", like so:

```json
    "filter": {
        "include": {
            "name": "<regex filter>"
        }
    }
```

By default the filter matches against the test binary name (e.g. `test_hybrid_mode_with_fake_sockets`), which runs all test cases inside that binary.
To filter down to a **single test case**, enable test discovery in the configure preset first:

```json
"cacheVariables": {
    "WITH_TEST_DISCOVERY": {
        "type": "BOOL",
        "value": "ON"
    }
}
```

With `WITH_TEST_DISCOVERY=ON`, each GTest case is registered as its own ctest entry under the name `<fixture>.<test_case>` (e.g. `test_hybrid_mode.test_connection_break_between_guests_and_router_recovers`).
The `filter.include.name` regex then matches against those individual names:

```json
"filter": {
    "include": {
        "name": "test_connection_break_between_guests_and_router_recovers"
    }
}
```

**Question**: I'd like to run the tests multiple times

Locate the CMakePresets.json file and adapt "execution" entry inside the preset named ci-network-tests:

```json
"execution": {
    "timeout": 150,
    "repeat": {
        "count": 5,
        "mode": "until-fail"
    }
}
```

**Question**: The log output is not displaying all the tests logs

Locate the CMakePresets.json file and in the "output" entry inside the preset named ci-network-tests, add the verbosity option.

You might also need to adapt the tests json configuration files to increase the log level.

```json
"output": {
    "maxFailedTestOutputSize": 1e6,
    "maxPassedTestOutputSize": 1e6,
    "outputOnFailure": true,
    "verbosity": "extra"
}
```
