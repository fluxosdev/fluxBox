libslirp 4.9.9 - https://gitlab.freedesktop.org/slirp/libslirp
The network behind fluxBox's network card, also used by QEMU and 86Box. It is linked into the program.
Licence: BSD 3-clause (LICENSE); see also COPYRIGHT.

src/ holds the unchanged C sources and headers of the release. glib/ is fluxBox's own and replaces
what the build of libslirp adds: a glib.h with the few functions of GLib that it uses, so that GLib
is not needed, and the generated libslirp-version.h.

To update it, replace the files in src/ and the version in glib/libslirp-version.h.
