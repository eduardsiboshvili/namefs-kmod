# NameFS for FreeBSD

NameFS for FreeBSD follows the AIX NameFS idea of publishing a local
object at another pathname. A directory publication can look like an
ordinary loopback mount, but NameFS can also publish one named endpoint
and keep a client pathname usable when the server replaces that endpoint.

## Examples

Publish a directory read-only, creating the destination if needed:

```sh
mount_namefs -p /srv/export /mnt/view
```

### Publish a regular file and replace it by name

Run on the FreeBSD host as root after loading NameFS:

```sh
t=$(mktemp -d /var/tmp/namefs-file.XXXXXXXX)
printf '%s\n' original > "$t/source"
mount_namefs -p "$t/source" "$t/published"

exec 3< "$t/published"
printf '%s\n' edited > "$t/source"
cat "$t/published"                       # edited

printf '%s\n' replacement > "$t/new"
mv -f "$t/new" "$t/source"
cat "$t/published"                       # replacement
cat <&3                                  # edited
exec 3<&-

umount "$t/published"
```

An in-place edit changes the file that is already open. Replacing the
source with `mv` changes which file the source name refers to. A new
open through NameFS follows the source name, while an existing file
descriptor continues to refer to the file it originally opened.

### Publish a UNIX socket

Publish just one UNIX socket name from an existing source directory:

```sh
mount_namefs -p -s service.sock /srv/export /mnt/view
```

Clients connect to `/mnt/view/service.sock`. The source socket does not
need to exist at mount time. After a restart, new connections resolve
the same name to the new socket.

### Keep a fixed client socket path across repeated binds

Run the setup once on the host as root. The directory view and the
separate client socket path must not overlap:

```sh
mkdir -p /srv/export
mount_namefs -p -s service.sock -w /var/run/namefs-service.sock \
    /srv/export /mnt/namefs-service
```

In the server terminal, remove any leftover socket name and listen
again. Do this for **each** server restart:

```sh
rm -f /srv/export/service.sock
nc -lU /srv/export/service.sock
```

In the client terminal, connect and type a line. It should appear in
the server terminal:

```sh
nc -U /var/run/namefs-service.sock
```

End the first session and stop the old listener if it is still running.
Run the server commands again, then run the **same client command**.
Repeat this cycle as often as needed: each new bind is picked up without
running `mount_namefs` again. A connection attempted before the new
listener is ready and the client path has been refreshed can fail briefly;
retry once both are ready.

For a fixed publication of the original socket instance instead, add
`-1` to the setup command and start the server **before** mounting.
After a new bind, that one-shot publication still refers to the
original socket instance.

## Arguments

```text
mount_namefs [-1Fdpr] [-o opts] [-s socket] [-w file] SOURCE TARGET
```

| Argument | Meaning |
| --- | --- |
| `SOURCE TARGET` | Existing source directory or regular file and a mount point of the same type. |
| `-d` | Require a directory source. |
| `-p` | Create the mount point if it does not exist. |
| `-r` | Mount read-only, the default. |
| `-F` | Expose existing FIFO nodes through a directory mount. |
| `-s socket` | Export one name from a directory; enables socket lookup and disables directory listing. With `-F`, the selected name may also be a FIFO unless using a file socket mount. |
| `-w file` | With `-s`, keep the socket published at this absolute host path. Creates an unbound socket node if needed. Run from the host as root. |
| `-1` | With `-w`, publish the current socket instance once. The source socket must already exist. |
| `-o opts` | Comma-separated options: `ro`, `rw`, `nosuid`, `noexec`, `mkdir` and `sockets`. `rw` is supported for regular-file mounts; `mkdir` enables mount-point creation; `sockets` exposes sockets through a directory mount without selecting just one name. |

## Behavior

NameFS runs as a loadable module on FreeBSD without a kernel patch. A
directory mount provides a view of the source hierarchy. With `-F` or
socket export enabled, lookup returns the native FIFO or socket vnode.
FIFO I/O and AF_UNIX connections use the underlying object directly.
Existing connections are unaffected by a server rebinding its name;
new connections through the directory view resolve that name again.

A one-shot publication stays attached to its original socket instance.
With `-w`, NameFS watches the source directory and updates the
published client path when the server replaces the source socket.
This affects new connections; it does not move an established
connection to a new listener. Removing the NameFS directory mount
stops updates. The separate client path remains mounted until you
unmount it. Use dedicated mount points and trusted directories.

## Build and install

On FreeBSD, with kernel sources matching the running kernel:

```sh
make SYSDIR=/usr/src/sys
make install SYSDIR=/usr/src/sys
kldload namefs
```

Installation places the utility in `/usr/local/sbin/mount_namefs` and
the module in `/boot/modules/namefs.ko`. If you have customized
`kern.module_path`, ensure it includes the module's install directory.
Installation does not load or enable the module at boot.

To uninstall, first unmount any NameFS mounts, then run:

```sh
kldunload namefs
make uninstall
```

Override `BINDIR` or `KMODDIR` on both install and uninstall to use
different directories. Both targets honor `DESTDIR` for staging.
