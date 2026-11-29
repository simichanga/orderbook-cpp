# build environment with GCC 16 (the first GCC with C++26 reflection).
#
#   docker build -t lob-gcc16 docker
#   docker run --rm -v "$PWD:/src" -w /src lob-gcc16 \
#       sh -c "cmake --preset gcc-release && cmake --build --preset gcc-release && ctest --preset gcc-release"
FROM gcc:16

RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build util-linux linux-perf \
 && rm -rf /var/lib/apt/lists/*
