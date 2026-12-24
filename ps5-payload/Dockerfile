# Build LocaLeShop-PS5 native `.elf` payloads on Windows/macOS/Linux with zero local SDK setup.
#
# Usage (from LocaLeShop-PS5/ps5-payload):
#   docker build -t localeshop-ps5-builder .
#   docker run --rm -v "${PWD}/..:/repo" -w /repo/ps5-payload localeshop-ps5-builder

FROM ubuntu:24.04

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates curl make clang lld git unzip \
    && rm -rf /var/lib/apt/lists/*

ENV PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk

# Install latest prebuilt ps5-payload-dev/sdk release
RUN curl -L -s https://github.com/ps5-payload-dev/sdk/releases/latest/download/ps5-payload-sdk.zip -o /tmp/ps5-sdk.zip && \
    unzip -q -o /tmp/ps5-sdk.zip -d /opt && \
    rm -f /tmp/ps5-sdk.zip

WORKDIR /src
CMD ["make", "clean", "all"]
