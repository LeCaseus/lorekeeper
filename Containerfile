# Build stage
FROM fedora:latest AS builder

RUN dnf install -y cmake gcc-c++ openssl-devel sqlite-devel && dnf clean all

WORKDIR /build
COPY httplib.h .
COPY CMakeLists.txt .
COPY vendor vendor
COPY main.cpp .
COPY lorekeeper.h .
COPY blog.cpp .
COPY reactions.cpp .
COPY guestbook.cpp .
COPY feed.cpp .
COPY sitemap.cpp .

RUN cmake -B build && cmake --build build

# Runtime stage
FROM fedora:latest

RUN dnf install -y openssl sqlite && dnf clean all

WORKDIR /app
COPY --from=builder /build/build/website_api .

EXPOSE 3050
CMD ["./website_api"]
