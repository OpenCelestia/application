# video_call build tweaks. Everything app-specific lives here; the shared
# tablet Makefile only knows this file through the generic app.mk include
# (same mechanism as ipc_camera/app.mk).
#
# Resolve gateway protocol symbols at link time; dlopen(libvideo_call_app)
# needs DT_NEEDED or relocation fails on the device - nova_main does NOT
# export nebula/talk symbols (unreferenced ones are gc-sectioned away).
# libnebula_protocol.so references zxing_scan_qrcode (from libzxing);
# without -lzxing, musl ld fails when dlopen pulls nebula_protocol.
VIDEO_CALL_SHLIB_LIBS := -L$(FRAMEWORK_INSTALL_DIR)/lib -lnebula_protocol -lrtsp_protocol \
	-L$(THIRD_PARTY_INSTALL_DIR)/zxing/lib -Wl,-rpath,/usr/lib \
	-Wl,--no-as-needed -lzxing -Wl,--as-needed
