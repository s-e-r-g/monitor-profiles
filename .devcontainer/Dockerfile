# Linux toolchain that cross-compiles MonitorProfiles.exe and the NSIS installer.
FROM debian:bookworm-slim
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++-mingw-w64-x86-64-posix binutils-mingw-w64-x86-64 nsis git ca-certificates \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
CMD ["sh", "build.sh"]
