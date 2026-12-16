#!/bin/sh
# Host-side tests: C++ frame codec + AT parsers, C++ <-> Python byte parity, the routing simulation
# (lib/hoplink/route.h; ROUTE_SEEDS=60 for more random fields) and the upload queue. No hardware needed.
set -e
cd "$(dirname "$0")/.."
mkdir -p .pio/native
clang++ -std=c++17 -Wall -Wextra -Werror -I lib/wxlink \
  lib/wxlink/wx_frame.cpp lib/wxlink/e5_parse.cpp test/native/test_link.cpp \
  -o .pio/native/test_link
.pio/native/test_link
python3 tools/test_parity.py .pio/native/test_link
clang++ -std=c++17 -O2 -Wall -Wextra -Werror -I lib/hoplink \
  lib/hoplink/link.cpp lib/hoplink/hmac_sha256.cpp lib/hoplink/route.cpp test/native/test_route.cpp \
  -o .pio/native/test_route
.pio/native/test_route
clang++ -std=c++17 -Wall -Wextra -Werror -I lib/cellmodem -I lib/hoplink \
  lib/cellmodem/test/host_queue.cpp -o .pio/native/host_queue
.pio/native/host_queue
