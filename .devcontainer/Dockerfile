# SPDX-License-Identifier: GPL-3.0-or-later
FROM node:24-bookworm-slim@sha256:f3690d9da7fcdea20facb2f14f08cbd0f6e442164d8b4bae44f11e850597b48f AS node
COPY .github/markdownlint/package.json .github/markdownlint/package-lock.json /opt/markdownlint/
RUN npm ci --prefix /opt/markdownlint --ignore-scripts --no-audit --no-fund

FROM mcr.microsoft.com/devcontainers/base:noble@sha256:88171bb581e19bbb45db77a16a3a5475e2f9ddce025b044c2e5a69a6a1e24fa1

RUN apt-get update \
    && apt-get install -y --no-install-recommends software-properties-common \
    && add-apt-repository --yes ppa:deadsnakes/ppa \
    && apt-get install -y --no-install-recommends \
        build-essential cmake curl gcc-mipsel-linux-gnu git glslc libvulkan-dev \
        ninja-build pkg-config python3.14-dev python3.14-venv spirv-tools vulkan-tools \
    && rm -rf /var/lib/apt/lists/*

# Keep the SDL3 revision and build options in sync with docs/LINUX_DEVELOPMENT.md.
RUN git init /opt/SDL \
    && git -C /opt/SDL remote add origin https://github.com/libsdl-org/SDL.git \
    && git -C /opt/SDL fetch --depth 1 origin 4efb4a0d95e8187a77f2574d197e6843e483c5bf \
    && git -C /opt/SDL checkout --detach FETCH_HEAD \
    && cmake -S /opt/SDL -B /opt/SDL/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_UNIX_CONSOLE_BUILD=ON \
        -DSDL_VULKAN=ON -DCMAKE_INSTALL_PREFIX=/usr/local \
    && cmake --build /opt/SDL/build --parallel 4 \
    && cmake --install /opt/SDL/build \
    && ldconfig \
    && test "$(pkg-config --modversion sdl3)" = 3.4.22 \
    && rm -rf /opt/SDL

# contrib-check finds markdownlint-cli2 on PATH. npm is here to install a newer one from its lock file.
COPY --from=node /usr/local/bin/node /usr/local/bin/node
COPY --from=node /usr/local/lib/node_modules/ /usr/local/lib/node_modules/
COPY --from=node /opt/markdownlint/ /opt/markdownlint/
RUN ln -s ../lib/node_modules/npm/bin/npm-cli.js /usr/local/bin/npm \
    && ln -s ../lib/node_modules/npm/bin/npx-cli.js /usr/local/bin/npx \
    && ln -s /opt/markdownlint/node_modules/markdownlint-cli2/markdownlint-cli2-bin.mjs \
        /usr/local/bin/markdownlint-cli2

COPY tools/requirements-lock.txt /opt/requirements-lock.txt
ENV PATH="/opt/nakagawa-venv/bin:${PATH}"
RUN python3.14 -m venv /opt/nakagawa-venv \
    && pip install --no-cache-dir --require-hashes -r /opt/requirements-lock.txt \
    && rm /opt/requirements-lock.txt
