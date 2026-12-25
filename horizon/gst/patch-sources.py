#!/usr/bin/env python3
"""Source changes for the Horizon GStreamer build (gst/build.sh runs this before meson).

Each entry replaces one exact snippet in a file under build/src/gstreamer. It is idempotent: a file
that already holds the new text is left alone, and a snippet that is in neither form stops the build
(the upstream source changed: look at it again).

Usage: patch-sources.py <gstreamer source dir>
"""
import os
import sys

GLIB = 'subprojects/glib-2.86.3'
LIBAV = 'subprojects/gst-libav/ext/libav'

PATCHES = [
    # No mount table on Horizon: the QNX branch is the "not implemented" one (no mounts).
    (GLIB + '/gio/gunixmounts.c',
     '#elif defined (HAVE_QNX)\n',
     '#elif defined (HAVE_QNX) || defined (__horizon__)\n'),
    # FILESYSTEM_USED reads statfs_buffer without the USE_STATFS/USE_STATVFS guard that
    # FILESYSTEM_SIZE has; neither is detected here.
    (GLIB + '/gio/glocalfile.c',
     '#else\n      g_file_info_set_attribute_uint64 (info, G_FILE_ATTRIBUTE_FILESYSTEM_USED, '
     'block_size * (statfs_buffer.f_blocks - statfs_buffer.f_bfree));\n#endif /* G_OS_WIN32 */',
     '#elif defined(USE_STATFS) || defined(USE_STATVFS)\n      g_file_info_set_attribute_uint64 (info, '
     'G_FILE_ATTRIBUTE_FILESYSTEM_USED, block_size * (statfs_buffer.f_blocks - statfs_buffer.f_bfree));\n'
     '#endif /* G_OS_WIN32 */'),
    # ... and no mount points either (the getfsent branch above is for the BSDs).
    (GLIB + '/gio/gunixmounts.c',
     '/* Common code {{{2 */\n#else\n#error No g_get_mount_table() implementation for system\n',
     '#elif defined (__horizon__)\n\n'
     'static GList *\n_g_get_unix_mount_points (void)\n{\n  return NULL;\n}\n\n'
     'static GUnixMountPoint **\n_g_unix_mount_points_get_from_file (const char *table_path,\n'
     '                                    uint64_t   *time_read_out,\n'
     '                                    size_t     *n_points_out)\n{\n'
     '  if (time_read_out != NULL)\n    *time_read_out = 0;\n'
     '  if (n_points_out != NULL)\n    *n_points_out = 0;\n  return NULL;\n}\n\n'
     '/* Common code {{{2 */\n#else\n#error No g_get_mount_table() implementation for system\n'),
    # AV1: gst-libav skips every library decoder of FFmpeg because GStreamer has its own plugins for them, but the
    # dav1d one is in gst-plugins-rs (Rust, not built) and FFmpeg's own av1 decoder needs hardware.
    (LIBAV + '/gstavviddec.c',
     '    if (!strncmp (in_plugin->name, "lib", 3)) {\n',
     '    if (!strncmp (in_plugin->name, "lib", 3) && strcmp (in_plugin->name, "libdav1d")) {\n'),
]


def main():
    src = sys.argv[1]
    for rel, old, new in PATCHES:
        path = os.path.join(src, rel)
        with open(path, encoding='utf-8') as f:
            text = f.read()
        if new in text:
            continue
        if text.count(old) != 1:
            sys.exit('patch-sources: %s: expected snippet found %d times' % (rel, text.count(old)))
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text.replace(old, new))
        print('patch-sources: patched', rel)


if __name__ == '__main__':
    main()
