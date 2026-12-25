/* What horizon_posix.o and horizon_fs.o call in the rest of horizon/src. Meson's link probes link those
 * two objects alone (gst/cross-horizon.txt), so a new call there made every probe fail: "frexp() is missing".
 * gst/build.sh adds this object to libgstcompat.a only while meson runs; wine.nro never sees it. Probes are
 * linked, not run. Another "undefined reference" in meson-log.txt: add the name here. */
void horizon_is_log_fd(void) {}
void horizon_socks_close(void) {}
void horizon_socks_sendmsg(void) {}
void horizon_socks_recvmsg(void) {}
void horizon_socks_handshaking(void) {}
void horizon_socks_poll(void) {}
void horizon_audio_file_opened(void) {}
void horizon_remote_wait(void) {}
void horizon_remote_pread(void) {}
