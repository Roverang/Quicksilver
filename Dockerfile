FROM debian:13-slim AS build
RUN apt-get update \
    && apt-get install -y --no-install-recommends cmake g++ ninja-build \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKSILVER_BUILD_TESTS=OFF \
    && cmake --build /build --target quicksilver \
    && strip /build/quicksilver \
    && mkdir /data

# The C++ runtime without a shell or package manager, run by an unprivileged user.
FROM gcr.io/distroless/cc-debian13:nonroot
COPY --from=build /build/quicksilver /usr/local/bin/quicksilver
COPY --from=build /src/LICENSE /usr/share/doc/quicksilver/LICENSE
# A new volume mounted here inherits this owner, so the server can write its log.
COPY --from=build --chown=nonroot:nonroot /data /data
WORKDIR /data
EXPOSE 6379
# Loopback inside a container cannot be reached from the host. What limits access is
# the published port: always publish it on 127.0.0.1, as compose.yaml does.
ENTRYPOINT ["/usr/local/bin/quicksilver", "--host", "0.0.0.0"]
