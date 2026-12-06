# Pinguin's AArch64 Ubuntu root: the Python integration tests run in it, and ios/tools/native_root.py takes
# NativeRoot.tar from it. build-guest-root.sh builds it for linux/arm64.
FROM ubuntu:26.04
COPY packages.txt /tmp/packages.txt
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $(grep -v '^#' /tmp/packages.txt) \
 && apt-get clean \
 && rm -rf /var/lib/apt/lists/* /tmp/packages.txt
