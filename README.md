# virtio-drivers

Guest drivers for virtio devices on systems that never had them: IRIX 6.5 under the
IRIS emulator (`irix/iris`), Mac OS X 10.0 to 10.15 under QEMU, and AIX 7.3 under QEMU's
`pseries` machine. Each driver
is named after the virtio device it drives, and has its own folder, build file, README and
release workflow.

## Drivers

| Driver | Platform | Device | Version | Maturity |
| --- | --- | --- | --- | --- |
| [virtio_9p](macos/virtio_9p) | Mac OS X | 9P transport (share, with `mount_9p`) | 0.3.0 | Stable on PowerPC 10.0 to 10.3 and Intel 10.4 to 10.13 |
| [virtio_blk](macos/virtio_blk) | Mac OS X | block | 0.2.9 | Stable on Intel 10.4 to 10.13 (boot disk); Beta on PowerPC 10.0 to 10.3 |
| [virtio_console](macos/virtio_console) | Mac OS X | console | 0.2.0 | Stable on PowerPC 10.0 to 10.3 |
| [virtio_input](macos/virtio_input) | Mac OS X | input (tablet, mouse) | 0.1.0 | Beta on PowerPC 10.0 to 10.3 |
| [virtio_net](macos/virtio_net) | Mac OS X | network | 0.2.2 | Stable on PowerPC 10.0 to 10.3 and Intel 10.5 to 10.13; Beta on 10.4 and 10.14 |
| [virtio_rng](macos/virtio_rng) | Mac OS X | entropy | 0.1.0 | Beta on PowerPC 10.0 to 10.3 (proven on 10.2) |
| [virtio_vsock](macos/virtio_vsock) | Mac OS X | socket | 0.2.4 | Beta on PowerPC 10.0 to 10.3 and Intel 10.6 |
| [virtio_serial](irix/virtio_serial) | IRIX | console (multiport) | date | Beta: runs on IP28 and IP35 |
| [virtio_9p](irix/virtio_9p) | IRIX | 9P transport | date | Beta: runs on IP28 and IP35 |
| [virtio_serial](aix/virtio_serial) | AIX | console (multiport) | | Beta: runs on AIX 7.3 TL4 under QEMU (TCG) |
| [virtio_9p](aix/virtio_9p) | AIX | 9P transport (share, with `mount_9p`) | | Beta: runs on AIX 7.3 TL4 under QEMU (TCG) |

[irix/virtio](irix/virtio) is the IRIX transport layer (split rings, virtio-mmio on GIO,
virtio-pci) that both IRIX drivers link in; [aix/virtio](aix/virtio) is AIX's (split rings,
virtio-pci, and the ODM Configure methods' common part).

**Stable**: runs end to end on the releases or machines named, in daily use by the test guests and
installers. **Beta**: runs end to end on some of them; the rest compile, or are not yet checked
live. Each driver's README says which.

## Layout

```
macos/<driver>/      sources, Makefile, component.sh (what CI builds), README.md, NOTES.md (design, evidence)
macos/ci/            builds and packages a kext in the Panther guest of the macosx-ppc runner
irix/<driver>/       sources, Makefile (smake), init script, tests, README.md
irix/virtio/         the shared transport layer and virtio.mk, which each IRIX Makefile includes
irix/ci/             builds, installs and describes an inst package in the IRIX guest
aix/<driver>/        sources, Makefile (AIX make), ODM definitions (.add), tests, README.md
aix/virtio/          the shared transport layer and virtio.mk, which each AIX Makefile includes
aix/tests/           boot-aix.sh (an AIX 7.3 guest with both devices) and ga.py (its guest agent)
aix/ci/              builds, installs, configures and removes an installp fileset in the AIX guest
ci/                  runner side, both platforms: package registry and update publisher uploads
tests/               host tests of the code that runs without a kernel (make -C tests)
.forgejo/workflows/  one workflow per driver: <platform>-<driver>.yml, and ci.yml
```

## Host tests

`make -C tests` builds and runs, on the build host, with ASan, UBSan and warnings as errors:
the IRIX split rings and 9P client (their tests are beside them, in `irix/*/tests`), the IRIX
`virtio_serial` driver as it is, against stand-ins for the IRIX kernel and a fake
virtio-serial device, the Mac OS X kext's 9P client, against stand-ins for the xnu
headers, and the AIX copies of the split rings and the 9P client. `ci.yml` runs them on every pull request and push, with coverage
([gocov](https://code.stei.gr/coverage)), and lints `ci/` with shellcheck and the sources with
cppcheck. The host tests live outside `irix/`, `macos/` and `aix/` so that changing them does not
rebuild and republish a driver.

## Releases

Each driver's workflow runs on a push to `main` that touches it, and on demand. It builds the
driver in its platform's guest, checks the package there, and publishes it twice:

- to this organisation's generic packages, as `<platform>_<driver>`, under its version and
  `latest`;
- to the update publisher, which serves it at `$UPDATES_URL/<platform>_<driver>/`; the IRIX
  packages are also listed on its IRIX landing page.

The AIX runner is a Mac outside the cluster, so the AIX workflows publish to the update
publisher from a cluster runner (`ubuntu-latest`), which takes the `.bff` from the registry.

Both uploads use the job's ID token: the registry accepts it through an Authorized Integration
whose audience is the organisation variable `AUD`, the publisher through its policy for this
repository and each workflow.

Everything about the runners and the infrastructure is configured on the organisation, not here:

| Name | Kind | What it is |
| --- | --- | --- |
| `AUD` | variable | audience of the Authorized Integration for package uploads |
| `PUBLISHER_URL` | variable | the update publisher's URL, as the runners reach it |
| `UPDATES_URL` | variable | where the update publisher serves the packages |
| `MACOS_GUEST_SSH` | variable | the Panther guest's ssh destination (`user@host`) |
| `MACOS_SHARE_DIR` | variable | the directory shared with the guest, as the runner sees it |
| `MACOS_GUEST_SHARE` | variable | the same directory, as the guest sees it |
| `MACOS_GUEST_PASSWORD` | variable | the guest account's sudo password |
| `IRIS_SSH_DIR` | variable | where the IRIX runner keeps the guest's ssh key |
| `AIX_RUNNER` | variable | the label of the runner beside the AIX 7.3 guest; unset, the AIX workflows do nothing |
| `AIX_GUEST_SSH` | variable | the AIX guest's ssh destination (`user@host`), as that runner reaches it |

## History

The drivers were separate repositories until 2026-11-10, imported here with their history:
`macos/virtioblock`, `virtioconsole`, `virtiotablet`, `virtionet`, `virtiorand`, `virtiovsock` and
`irix/virtio` (whose `vioser` and `p9fs` are now `virtio_serial` and `virtio_9p`).

## Mirror

This repository lives at <https://git.stei.gr/virtualization/virtio-drivers>;
<https://github.com/steigr/virtio-drivers> is a mirror of it. Pull requests opened on GitHub are imported
there, reviewed and merged, and reach GitHub with the next export.
