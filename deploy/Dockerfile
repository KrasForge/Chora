# syntax=docker/dockerfile:1
# Everything is pinned: the base by digest, Debian packages (Mesa among them) by snapshot date.
#
#   docker build -f deploy/Dockerfile --target test -t chora-test . && docker run --rm --network none chora-test
#   docker build -f deploy/Dockerfile --target headless -t chora-headless .
FROM debian:trixie-slim@sha256:faa19aad47c2bab02ff384beff2e98af8a452d6a089015a639b502e123d48979 AS headless-base

FROM headless-base AS base
ARG SNAPSHOT=20261218T000000Z
RUN printf 'deb [check-valid-until=no] http://snapshot.debian.org/archive/debian/%s trixie main\ndeb [check-valid-until=no] http://snapshot.debian.org/archive/debian-security/%s trixie-security main\n' "$SNAPSHOT" "$SNAPSHOT" > /etc/apt/sources.list \
 && rm -f /etc/apt/sources.list.d/* \
 && apt-get update -o Acquire::Retries=5 \
 && apt-get install -y --no-install-recommends -o Acquire::Retries=5 python3 libegl1 libegl-mesa0 libgl1-mesa-dri \
 && rm -rf /var/lib/apt/lists/*

FROM base AS build
RUN apt-get update -o Acquire::Retries=5 \
 && apt-get install -y --no-install-recommends -o Acquire::Retries=5 g++ cmake ninja-build \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build /tmp/build

FROM build AS test
RUN useradd --uid 10001 --create-home chora && chown -R chora /tmp/build
USER 10001
ENV CHORA_REQUIRE_EGL=1
CMD ["ctest", "--test-dir", "/tmp/build", "-j4", "--output-on-failure"]

# The simulator alone, on the bare base image: no Mesa, no Python.
FROM headless-base AS headless
COPY --from=build /tmp/build/chora-cli /usr/local/bin/
USER 10001:10001
ENTRYPOINT ["chora-cli"]
CMD ["selftest"]
