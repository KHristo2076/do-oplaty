FROM debian:bookworm-slim@sha256:e67eeead736ff7bbe258ef088bff683635c561b1fcfefad0806c1df4ab49ce0e AS runtime-deps
RUN sed -i -e 's|http://deb.debian.org/debian-security|http://snapshot.debian.org/archive/debian-security/20261201T000000Z|' \
        -e 's|http://deb.debian.org/debian$|http://snapshot.debian.org/archive/debian/20261201T000000Z|' \
        -e '/^Signed-By:/a Check-Valid-Until: no' /etc/apt/sources.list.d/debian.sources \
    && apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
       ca-certificates libcurl4 libjson-c5 libpq5 libstdc++6 \
    && rm -rf /var/lib/apt/lists/*

FROM runtime-deps AS build
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
       g++ make libcurl4-openssl-dev libjson-c-dev libpq-dev \
    && rm -rf /var/lib/apt/lists/*
# cpp-httplib v0.69.0
ADD --checksum=sha256:f2505ecaf6e3148a4dea8be7e4edb5caf47ddfc02cc9edd7c75adca91476d05e https://raw.githubusercontent.com/yhirose/cpp-httplib/22a57ffeba9f319d529ae8a1380773eaee591678/httplib.h /usr/local/include/httplib.h
ADD --checksum=sha256:4b45cbe16d7b71b89ae6127e26e0d90a029198ca5e958ad8e3d0b8bbed364d8b https://raw.githubusercontent.com/yhirose/cpp-httplib/22a57ffeba9f319d529ae8a1380773eaee591678/LICENSE /opt/licenses/cpp-httplib
WORKDIR /build
COPY Makefile .
COPY src/*.cpp src/*.hpp src/
RUN make build CXX=g++ PG_CONFIG=pg_config \
    && strip --strip-unneeded build/do-oplaty

FROM runtime-deps
WORKDIR /app
COPY --from=build /build/build/do-oplaty /usr/local/bin/do-oplaty
COPY --from=build --chmod=0444 /opt/licenses/cpp-httplib /usr/share/doc/cpp-httplib-LICENSE
COPY web/card.css web/card.css
USER 65532:65532
EXPOSE 8090
ENTRYPOINT ["/usr/local/bin/do-oplaty"]
