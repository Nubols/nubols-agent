ARG BASE=ubuntu:22.04@sha256:0a9887931b0e38af2e3487ed39e29436b0535c4f3f52e57745baaf79d1898956
# TLS_MODE=mbedtls (default): statically link pinned mbedTLS + minimal libcurl (lowest RSS, no OpenSSL/libcurl runtime deps).
# TLS_MODE=system:            dynamically link OS libcurl + OpenSSL defaults.
ARG TLS_MODE=mbedtls

FROM ${BASE} AS build
ARG TLS_MODE=mbedtls
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get upgrade -y && apt-get install -y --no-install-recommends \
    build-essential make zlib1g-dev ca-certificates python3 binutils \
    $(if [ "$TLS_MODE" = "system" ]; then echo "libcurl4-openssl-dev libssl-dev"; fi)
COPY scripts/build-minimal-mbedtls.sh scripts/build-minimal-curl.sh /tmp/
RUN if [ "$TLS_MODE" = "mbedtls" ]; then \
      CFLAGS='-Os -march=x86-64 -mtune=generic -ffunction-sections -fdata-sections' \
        sh /tmp/build-minimal-mbedtls.sh /opt/minimal-mbedtls && \
      CFLAGS='-Os -march=x86-64 -mtune=generic -ffunction-sections -fdata-sections' \
        MBEDTLS_PREFIX=/opt/minimal-mbedtls \
        sh /tmp/build-minimal-curl.sh /opt/minimal-curl; \
    fi && rm -f /tmp/build-minimal-mbedtls.sh /tmp/build-minimal-curl.sh
WORKDIR /src
COPY Makefile VERSION ./
COPY src/ src/
COPY include/ include/
COPY resources/ resources/
COPY docs/ docs/
COPY scripts/ scripts/
COPY tests/ tests/
COPY mk/ mk/
COPY profiling/ profiling/
ARG BASE
ARG REVISION
ARG DIRTY
# Parallel compile jobs; the output does not depend on it.
ARG JOBS=2
ENV NUBOLS_SOURCE_REVISION=${REVISION} NUBOLS_SOURCE_DIRTY=${DIRTY} NUBOLS_BUILD_BASE_IMAGE=${BASE} NUBOLS_TLS_MODE=${TLS_MODE}
RUN if [ "$TLS_MODE" = "mbedtls" ]; then \
      make -j"$JOBS" nubols CURL_PREFIX=/opt/minimal-curl MBEDTLS_PREFIX=/opt/minimal-mbedtls OPT='-Os -march=x86-64 -mtune=generic'; \
    else \
      make -j"$JOBS" nubols OPT='-Os -march=x86-64 -mtune=generic'; \
    fi && strip nubols
RUN mkdir /out && cp nubols /out/nubols && \
    python3 tests/compatibility/artifact.py nubols /out/manifest.json && \
    dpkg-query -W > /out/build-packages.txt
FROM build AS upgrade-fixture
ARG TLS_MODE=mbedtls
# Test-only second version: never a historical release or a publication candidate.
RUN printf '0.0.0-fixture\n' > VERSION && \
    if [ "$TLS_MODE" = "mbedtls" ]; then \
      NUBOLS_SOURCE_DIRTY=true make -j"$JOBS" nubols CURL_PREFIX=/opt/minimal-curl MBEDTLS_PREFIX=/opt/minimal-mbedtls OPT='-Os -march=x86-64 -mtune=generic'; \
    else \
      NUBOLS_SOURCE_DIRTY=true make -j"$JOBS" nubols OPT='-Os -march=x86-64 -mtune=generic'; \
    fi && \
    strip nubols && cp nubols /out/nubols && NUBOLS_SOURCE_DIRTY=true python3 tests/compatibility/artifact.py nubols /out/manifest.json
FROM scratch AS artifact
COPY --from=build /out/ /

FROM scratch AS fixture-artifact
COPY --from=upgrade-fixture /out/ /
