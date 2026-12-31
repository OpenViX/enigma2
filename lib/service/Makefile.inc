noinst_LIBRARIES += service/libenigma_service.a

service_libenigma_service_a_CXXFLAGS = \
$(LIBXINE_CFLAGS)

service_libenigma_service_a_SOURCES = \
service/event.cpp \
service/listboxservice.cpp \
service/listboxservicetpl.cpp \
service/service.cpp \
service/servicedvb.cpp \
service/servicedvbrecord.cpp \
service/servicedvbfcc.cpp \
service/servicefs.cpp \
service/servicemp3.cpp \
service/servicemp3record.cpp \
service/serviceext3.cpp \
service/sharedstream.cpp \
service/servicem2ts.cpp \
service/servicedvbstream.cpp \
service/servicehdmi.cpp \
service/servicepeer.cpp \
service/servicets.cpp \
service/servicewebts.cpp \
service/audiochanneldetector.cpp

if HAS_SOFTWARE_HDR_DETECTION
service_libenigma_service_a_SOURCES += \
service/hevc_hdr.cpp \
service/hdrdetector.cpp
endif

serviceincludedir = $(pkgincludedir)/lib/service
serviceinclude_HEADERS = \
service/event.h \
service/iservice.h \
service/listboxservice.h \
service/listboxservicetpl.h \
service/service.h \
service/servicedvb.h \
service/servicedvbrecord.h \
service/servicedvbfcc.h \
service/servicefs.h \
service/servicemp3.h \
service/servicemp3record.h \
service/serviceext3.h \
service/sharedstream.h \
service/servicem2ts.h \
service/servicedvbstream.h \
service/servicehdmi.h \
service/servicepeer.h \
service/servicets.h \
service/servicewebts.h \
service/audiochanneldetector.h

if HAS_SOFTWARE_HDR_DETECTION
serviceinclude_HEADERS += \
service/hevc_hdr.h \
service/hdrdetector.h
endif

if HAVE_LIBXINE
service_libenigma_service_a_SOURCES += \
service/servicexine.cpp
serviceinclude_HEADERS += \
service/servicexine.h
endif

if HAVE_LIBDDVD
service_libenigma_service_a_SOURCES += \
service/servicedvd.cpp
serviceinclude_HEADERS += \
service/servicedvd.h
endif

if HAVE_EXT3PLAYER
# the player of exteplayer3 as a module, loaded for every 5002 playback (see ext3/include/ext3player.h)
pkglib_LTLIBRARIES += service/libenigma2_ext3player.la

service_libenigma2_ext3player_la_SOURCES = \
	service/ext3/main/ext3_main.c \
	service/ext3/main/ext3_record.c \
	service/ext3/container/container.c \
	service/ext3/container/container_ffmpeg.c \
	service/ext3/manager/manager.c \
	service/ext3/manager/audio.c \
	service/ext3/manager/video.c \
	service/ext3/manager/subtitle.c \
	service/ext3/output/output_subtitle.c \
	service/ext3/output/output.c \
	service/ext3/output/linuxdvb_buffering.c \
	service/ext3/output/graphic_subtitle.c \
	service/ext3/output/hisi_ao.c \
	service/ext3/output/hisi_avplay.c \
	service/ext3/output/bcm_ao.c \
	service/ext3/output/linuxdvb_mipsel.c \
	service/ext3/output/writer/common/pes.c \
	service/ext3/output/writer/common/misc.c \
	service/ext3/output/writer/common/writer.c \
	service/ext3/output/writer/mipsel/writer.c \
	service/ext3/output/writer/mipsel/aac.c \
	service/ext3/output/writer/mipsel/ac3.c \
	service/ext3/output/writer/mipsel/bcma.c \
	service/ext3/output/writer/mipsel/mp3.c \
	service/ext3/output/writer/mipsel/pcm.c \
	service/ext3/output/writer/mipsel/lpcm.c \
	service/ext3/output/writer/mipsel/dts.c \
	service/ext3/output/writer/mipsel/amr.c \
	service/ext3/output/writer/mipsel/h265.c \
	service/ext3/output/writer/mipsel/h264.c \
	service/ext3/output/writer/mipsel/mjpeg.c \
	service/ext3/output/writer/mipsel/mpeg2.c \
	service/ext3/output/writer/mipsel/mpeg4.c \
	service/ext3/output/writer/mipsel/divx3.c \
	service/ext3/output/writer/mipsel/vp.c \
	service/ext3/output/writer/mipsel/wmv.c \
	service/ext3/output/writer/mipsel/vc1.c \
	service/ext3/playback/playback.c \
	service/ext3/tools/ca_bundle.c \
	service/ext3/tools/debug.c \
	service/ext3/tools/hevc_hdr.c \
	service/ext3/tools/pcm_export.c \
	service/ext3/tools/strbuffer.c \
	service/ext3/external/ffmpeg/src/bitstream.c \
	service/ext3/external/ffmpeg/src/latmenc.c \
	service/ext3/external/ffmpeg/src/mpeg4audio.c \
	service/ext3/external/ffmpeg/src/xiph.c \
	service/ext3/external/plugins/src/png.c

service_libenigma2_ext3player_la_CPPFLAGS = \
	-I$(srcdir)/service/ext3/include \
	-I$(srcdir)/service/ext3/external \
	-DEXT3_BUILDING_PLAYER \
	-include $(srcdir)/service/ext3/include/ext3_defs.h \
	$(FFMPEG_CFLAGS)

service_libenigma2_ext3player_la_CFLAGS = -fexceptions -fvisibility=hidden -Wno-unused-parameter -Wno-unused-but-set-variable -Wno-unused-function

service_libenigma2_ext3player_la_LDFLAGS = -module -avoid-version -shared -Wl,-Bsymbolic
service_libenigma2_ext3player_la_LIBADD = $(FFMPEG_LIBS) -lpthread -lm $(LIBDL_LIBS)

# the process that runs one playback of the module (see ext3/main/ext3_host.c): a playback that does not end is a signal
bin_PROGRAMS = service/enigma2_ext3host

service_enigma2_ext3host_SOURCES = service/ext3/main/ext3_host.c
service_enigma2_ext3host_CPPFLAGS = -I$(srcdir)/service/ext3/include
service_enigma2_ext3host_LDADD = -lpthread $(LIBDL_LIBS)

# exteplayer3 for the plugins that start the binary: a script that runs the host (enigma2 links /usr/bin/exteplayer3 to
# it when there is no exteplayer3, see eServiceFactoryExt3)
bin_SCRIPTS = service/enigma2_exteplayer3
CLEANFILES += service/enigma2_exteplayer3
service/enigma2_exteplayer3: $(srcdir)/service/ext3/main/enigma2_exteplayer3.in Makefile
	$(AM_V_GEN)$(MKDIR_P) service && sed -e 's|@bindir@|$(bindir)|' -e 's|@libdir@|$(libdir)|' $(srcdir)/service/ext3/main/enigma2_exteplayer3.in > $@ && chmod +x $@

EXTRA_DIST += \
	service/ext3/LICENSE \
	service/ext3/main/enigma2_exteplayer3.in \
	service/ext3/include/ext3_host_wire.h \
	service/ext3/container/buff_ffmpeg.c \
	service/ext3/container/cc_data.c \
	service/ext3/container/cc_ffmpeg.c \
	service/ext3/container/drm_key_ffmpeg.c \
	service/ext3/container/flv2mpeg4_ffmpeg.c \
	service/ext3/container/lead_limit.c \
	service/ext3/container/live_preroll.c \
	service/ext3/container/mpeg4p2_ffmpeg.c \
	service/ext3/container/output_pacing.c \
	service/ext3/container/wrapped_ffmpeg.c \
	service/ext3/external/ffmpeg/get_bits.h \
	service/ext3/external/ffmpeg/latmenc.h \
	service/ext3/external/ffmpeg/mathops.h \
	service/ext3/external/ffmpeg/mpeg4audio.h \
	service/ext3/external/ffmpeg/put_bits.h \
	service/ext3/external/ffmpeg/xiph.h \
	service/ext3/external/plugins/png.h \
	service/ext3/include/aac.h \
	service/ext3/include/avcc.h \
	service/ext3/include/bcm_ao.h \
	service/ext3/include/bcm_ioctls.h \
	service/ext3/include/ca_bundle.h \
	service/ext3/include/common.h \
	service/ext3/include/container.h \
	service/ext3/include/debug.h \
	service/ext3/include/drm_key16.h \
	service/ext3/include/ext3_defs.h \
	service/ext3/include/ext3player.h \
	service/ext3/include/ffmpeg_metadata.h \
	service/ext3/include/hevc_hdr.h \
	service/ext3/include/hisi_ao.h \
	service/ext3/include/hisi_avplay.h \
	service/ext3/include/manager.h \
	service/ext3/include/misc.h \
	service/ext3/include/output.h \
	service/ext3/include/pcm.h \
	service/ext3/include/pcm_export.h \
	service/ext3/include/pes.h \
	service/ext3/include/playback.h \
	service/ext3/include/pts_clock.h \
	service/ext3/include/rec_teletext.h \
	service/ext3/include/rec_timeline.h \
	service/ext3/include/stm_ioctls.h \
	service/ext3/include/strbuffer.h \
	service/ext3/include/version.h \
	service/ext3/include/writer.h \
	service/ext3/output/writer/mipsel/dts_frame.h
endif
