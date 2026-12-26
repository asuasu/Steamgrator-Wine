/* Stubs for meson's link probes, which only link horizon_posix.o and horizon_fs.o. Never in wine.nro.
 * If every probe fails with an "undefined reference" in meson-log.txt, add the name here. */
void horizon_is_log_fd(void) {}
void horizon_socks_close(void) {}
void horizon_socks_sendmsg(void) {}
void horizon_socks_recvmsg(void) {}
void horizon_socks_handshaking(void) {}
void horizon_socks_poll(void) {}
void horizon_audio_file_opened(void) {}
void horizon_remote_wait(void) {}
void horizon_remote_pread(void) {}
