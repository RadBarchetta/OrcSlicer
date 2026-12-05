# Orc Slicer in Docker

With Docker in Linux container mode, load the release image and start it from
the repository root:

```sh
docker load -i build/release-packages/OrcSlicer_Docker_V1.0.1_linux_amd64.tar
docker compose -f scripts/docker/compose.yaml up --no-build -d
```

To build directly from the checkout:

```sh
docker compose -f scripts/docker/compose.yaml up --build -d
```

Open [the desktop](http://localhost:6080/vnc.html?autoconnect=true).
The browser endpoint has no login and Compose publishes it on localhost.
The first build compiles the Linux application and its dependencies.

The named volumes preserve the slicer profile and the `/projects` folder.
Transfer projects with `docker compose -f scripts/docker/compose.yaml cp`:

```sh
docker compose -f scripts/docker/compose.yaml cp ./model.3mf orc-slicer:/projects/model.3mf
docker compose -f scripts/docker/compose.yaml cp orc-slicer:/projects/model.gcode ./model.gcode
```

The container starts with a fresh Linux profile. It installs the bundled
Anycubic Cloud plugin and its dependencies on first launch. Approve the plugin
permissions in the desktop. The image includes no account sessions or Windows
printer configuration. For Kobra setup, see [Anycubic Device mode](../../docs/anycubic-cloud.md).

For CLI slicing, pass arguments directly to the image. For example:

```sh
docker run --rm orc-slicer:1.0.1 --help
```

Stop the desktop with `docker compose -f scripts/docker/compose.yaml down`.
