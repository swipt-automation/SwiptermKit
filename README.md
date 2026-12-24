<h1 align="center">SwiptermKit</h1>

<p align="center">A container engine for iOS.</p>

## Requirements

- iOS 15.0+

## Architecture

### Linux containers

- VMM: A high-performance user-space system emulator that boots unmodified Linux kernels without JIT or hypervisor entitlements, and runs guest code through a native ARM64 JIT when the host has prepared executable memory. It exposes the CPU features of the host, supports 4K and 16K page kernels and nested KVM, and returns idle guest memory to the host.
- Native Kernel: An optional Linux kernel compiled to Mach-O and linked into the app, which runs as host code and leaves only user space to the VMM. Programs that need 4K pages run on it in a compatibility mode. Built in [swipterm-kernel](https://github.com/swipt-automation/swipterm-kernel).
- Root Image Builder: Builds bootable ext4 root images from distribution rootfs archives, OCI images pulled from registries or loaded from `docker save` and OCI layout archives, and kernel packages on the host, and exports them back to archives.
- Guest Runtime (`swiptermd`): A lightweight initramfs and guest agent handling terminal sessions, file transfer, host integration, and system init handoff.
- Storage: VirtioFS shares of host directories, and root images attached to a running container as disks, with processes in namespaces of their own.
- Network Stack: High-performance user-space NAT networking and automatic port mirroring built on [sing-tun](https://github.com/SagerNet/sing-tun), with access to host services, UDP multicast on the physical network, and DNS through the resolver of the host.
- USB: Passthrough of USB devices to containers from USB/IP servers on the network or behind a local socket.
- Host Integration: Commands and character devices implemented in Swift, a clipboard shared with Wayland and command-line programs, and CPU and energy usage of each process.

### macOS containers

- Runner: Loads macOS programs into iOS processes and runs them natively, without a virtual machine. It has its own dynamic loader and gives each container its own file system, users, services and sandbox.
- Base System: The read-only macOS command-line tools, libraries and frameworks that iOS lacks, built and packaged in [swipterm-darwin-system](https://github.com/swipt-automation/swipterm-darwin-system).
- Data Volume: The writable part of a container, which can be exported and imported. Homebrew installs into it.
- Xcode: Installs Xcode from the archive that Apple distributes, and runs `xcodebuild` and its toolchains.
- Network: The ports of each container are its own, and the port mirroring of Linux containers makes them available on the device.
- USB: Passthrough of USB devices from the same USB/IP servers, which programs find in IOKit. Drivers for USB serial adapters provide `/dev/cu.*` and `/dev/tty.*`.
- Host Integration: Host directories mounted into running containers, the same commands implemented in Swift, and CPU and energy usage of each process.

## License

```text
Copyright (C) 2026 by nekohasekai <i@sekai.icu>

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program. If not, see <http://www.gnu.org/licenses/>.

In addition, no derivative work may use the name or imply association
with this application without prior consent.
```
