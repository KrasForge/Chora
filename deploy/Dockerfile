# syntax=docker/dockerfile:1
# Everything is pinned: the base by digest, Debian packages (Mesa among them) by snapshot date,
# Python packages by hash. Stages: build, test (what CI runs, without a network), runtime.
#
#   docker build -f deploy/Dockerfile --target test -t chora-test . && docker run --rm --network none chora-test
#   docker build -f deploy/Dockerfile -t chora .
FROM debian:trixie-slim@sha256:faa19aad47c2bab02ff384beff2e98af8a452d6a089015a639b502e123d48979 AS base
ARG SNAPSHOT=20261218T000000Z
RUN printf 'deb [check-valid-until=no] http://snapshot.debian.org/archive/debian/%s trixie main\ndeb [check-valid-until=no] http://snapshot.debian.org/archive/debian-security/%s trixie-security main\n' "$SNAPSHOT" "$SNAPSHOT" > /etc/apt/sources.list \
 && rm -f /etc/apt/sources.list.d/* \
 && apt-get update -o Acquire::Retries=5 \
 && apt-get install -y --no-install-recommends -o Acquire::Retries=5 python3 libegl1 libegl-mesa0 libgl1-mesa-dri libgl1 libx11-6 \
 && rm -rf /var/lib/apt/lists/*

FROM base AS build
RUN apt-get update -o Acquire::Retries=5 \
 && apt-get install -y --no-install-recommends -o Acquire::Retries=5 g++ cmake ninja-build python3-dev python3-venv \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY deploy/requirements.lock deploy/requirements-build.lock /locks/
RUN python3 -m venv /opt/chora && /opt/chora/bin/pip install --no-cache-dir --require-hashes --no-deps -r /locks/requirements.lock \
 && python3 -m venv /opt/build && /opt/build/bin/pip install --no-cache-dir --require-hashes --no-deps -r /locks/requirements-build.lock
COPY . .
RUN PATH=/opt/build/bin:$PATH /opt/build/bin/pip wheel --no-deps --no-build-isolation -w /wheels . \
 && /opt/chora/bin/pip install --no-deps --no-index /wheels/*.whl

FROM build AS test
# Test tools live next to the runtime packages here only.
RUN /opt/chora/bin/pip install --no-cache-dir --require-hashes --no-deps -r /locks/requirements-build.lock \
 && cmake -S . -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null \
 && cmake --build /tmp/build --target chora_tests \
 && useradd --uid 10001 --create-home chora && chown -R chora /tmp/build
USER 10001
ENV CHORA_REQUIRE_EGL=1 PYTHONDONTWRITEBYTECODE=1
CMD ["sh", "-ec", "ctest --test-dir /tmp/build -L chora -j4 --output-on-failure && /opt/chora/bin/python -m pytest -q -p no:cacheprovider python/tests"]

FROM base AS runtime
LABEL org.opencontainers.image.source=https://github.com/KrasForge/Chora org.opencontainers.image.licenses=MIT
COPY --from=build /opt/chora /opt/chora
RUN useradd --uid 10001 --no-create-home --home-dir /work --shell /usr/sbin/nologin chora && install -d -o 10001 -g 10001 /work
ENV PATH=/opt/chora/bin:/usr/bin:/bin PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1 MESA_SHADER_CACHE_DISABLE=true
USER 10001:10001
WORKDIR /work
EXPOSE 8200
HEALTHCHECK --interval=30s --timeout=3s CMD ["python", "-c", "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8200/healthz', timeout=2)"]
ENTRYPOINT ["chora"]
CMD ["serve"]
