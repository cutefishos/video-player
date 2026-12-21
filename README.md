# Video Player

The video player of Cutefish Desktop. It plays local files and network
streams through libmpv, with subtitles, folder playlists, resume and seek-bar
previews, behind overlay controls that hide while the video plays.

<img src="screenshots/video-player.png" alt="Video Player" width="913">

## Dependencies

Video Player uses cutefish-toolkit, libmpv and ICU. Its file thumbnailer
uses FFmpeg and libpng.

```sh
sudo apt install cmake pkg-config libmpv-dev libicu-dev libgtest-dev \
    libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libpng-dev
```

The tests make their sample clips with `ffmpeg`.

## Build and install

```sh
mkdir build
cd build
cmake -DCMAKE_INSTALL_PREFIX=/usr ..
make
sudo make install
```

## Tests

```sh
cmake -DBUILD_TESTING=ON ..
make
dbus-run-session -- ctest --output-on-failure
```

## License

BSD-3-Clause; see [LICENSE](LICENSE).
