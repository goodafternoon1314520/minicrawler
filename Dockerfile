FROM ubuntu:24.04 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends build-essential cmake pkg-config libmysqlclient-dev libssl-dev \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY src ./src
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DMC_BUILD_TESTS=OFF \
 && cmake --build build -j"$(nproc)"

FROM ubuntu:24.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends libmysqlclient21 libssl3t64 ca-certificates libc-gconv-modules-extra\
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --no-create-home crawler
COPY --from=build /src/build/minicrawler /usr/local/bin/minicrawler
COPY --from=build /src/build/mc-index /usr/local/bin/mc-index
COPY --from=build /src/build/mc-search /usr/local/bin/mc-search
COPY --from=build /src/build/mc-server /usr/local/bin/mc-server
USER crawler
ENTRYPOINT ["minicrawler"]