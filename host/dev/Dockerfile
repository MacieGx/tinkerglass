# The test environment, and nothing else: Node (pnpm through corepack, at the version
# package.json names) and a C compiler on Linux. `./tg dev test` runs the repository's own tests
# in it wherever they can't all run natively (Windows, macOS); the checkout comes in as a volume.
FROM node:24.11.0-bookworm-slim
RUN apt-get update \
 && apt-get install -y --no-install-recommends gcc libc6-dev \
 && rm -rf /var/lib/apt/lists/* \
 && corepack enable
ENV COREPACK_ENABLE_DOWNLOAD_PROMPT=0
