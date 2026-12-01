# Builds Chrono Rift in a clean Ubuntu 24.04 image (SFML 2.6).
#
#   docker build -t chrono-rift .
#   docker run --rm chrono-rift            # headless: the computer plays both sides to the end
#
# To see the window from Docker on Linux or WSL (WSLg), share the X display:
#   docker run --rm -it -e DISPLAY=$DISPLAY -v /tmp/.X11-unix:/tmp/.X11-unix chrono-rift ./bin/arbiter
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ make libsfml-dev fonts-dejavu-core \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . .
RUN make

CMD ["./bin/arbiter", "2", "1", "--autoplay"]
