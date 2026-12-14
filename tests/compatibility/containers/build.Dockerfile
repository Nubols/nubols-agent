ARG BASE=ubuntu:22.04@sha256:0a9887931b0e38af2e3487ed39e29436b0535c4f3f52e57745baaf79d1898956
FROM ${BASE} AS build
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get upgrade -y && apt-get install -y --no-install-recommends \
    build-essential make libssl-dev zlib1g-dev ca-certificates python3 binutils
COPY scripts/build-minimal-curl.sh /tmp/build-minimal-curl.sh
RUN CFLAGS='-Os -march=x86-64 -mtune=generic -ffunction-sections -fdata-sections' \
    sh /tmp/build-minimal-curl.sh /opt/minimal-curl && rm -f /tmp/build-minimal-curl.sh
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
ENV NUBOLS_SOURCE_REVISION=${REVISION} NUBOLS_SOURCE_DIRTY=${DIRTY} NUBOLS_BUILD_BASE_IMAGE=${BASE}
RUN make -j2 nubols CURL_PREFIX=/opt/minimal-curl OPT='-Os -march=x86-64 -mtune=generic' && strip nubols
RUN mkdir /out && cp nubols /out/nubols && \
    python3 tests/compatibility/artifact.py nubols /out/manifest.json && \
    dpkg-query -W > /out/build-packages.txt
FROM build AS upgrade-fixture
# Test-only second version: never a historical release or a publication candidate.
RUN printf '0.0.0-fixture\n' > VERSION && NUBOLS_SOURCE_DIRTY=true make -j2 nubols CURL_PREFIX=/opt/minimal-curl OPT='-Os -march=x86-64 -mtune=generic' && \
    strip nubols && cp nubols /out/nubols && NUBOLS_SOURCE_DIRTY=true python3 tests/compatibility/artifact.py nubols /out/manifest.json
FROM scratch AS artifact
COPY --from=build /out/ /

FROM scratch AS fixture-artifact
COPY --from=upgrade-fixture /out/ /
