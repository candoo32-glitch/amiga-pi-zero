CIRCLEHOME ?= ../../../circle-upstream
PROJECTROOT := ../..

OBJS = main.o kernel.o webserver.o
CONTENT = index.h
CATALOG_CONTENT = disk_catalog.h
DISK_CATALOG = disk_catalog.json
CPPFLAGS += -I$(PROJECTROOT)/emulator/include -I$(PROJECTROOT)/bootloader
CORE_BUILD_DIR ?= build
HDMI_AUDIO ?= 1
CPPFLAGS += -DAMIGA_HDMI_AUDIO=$(HDMI_AUDIO)
HDMI_DIRECT_FB ?= 0
CPPFLAGS += -DAMIGA_HDMI_DIRECT_FB=$(HDMI_DIRECT_FB)
LIBS = $(PROJECTROOT)/emulator/$(CORE_BUILD_DIR)/libamiga-core.a \
	$(CIRCLEHOME)/addon/wlan/hostap/wpa_supplicant/libwpa_supplicant.a \
	$(CIRCLEHOME)/addon/wlan/libwlan.a \
	$(CIRCLEHOME)/addon/fatfs/libfatfs.a \
	$(CIRCLEHOME)/addon/SDCard/libsdcard.a \
	$(CIRCLEHOME)/lib/usb/gadget/libusbgadget.a \
	$(CIRCLEHOME)/lib/net/libnet.a \
	$(CIRCLEHOME)/lib/sound/libsound.a \
	$(CIRCLEHOME)/lib/sched/libsched.a \
	$(CIRCLEHOME)/lib/usb/libusb.a \
	$(CIRCLEHOME)/lib/input/libinput.a \
	$(CIRCLEHOME)/lib/fs/libfs.a \
	$(CIRCLEHOME)/lib/libcircle.a

include $(CIRCLEHOME)/Rules.mk


index.h: index.html
	@echo "  GEN   $@"
	@$(CIRCLEHOME)/tools/converttool $< > $@

$(CATALOG_CONTENT): $(DISK_CATALOG)
	@echo "  GEN   $@"
	@$(CIRCLEHOME)/tools/converttool $< > $@

webserver.o: $(CONTENT) $(CATALOG_CONTENT)

EXTRACLEAN = $(CONTENT) $(CATALOG_CONTENT)
-include $(DEPS)
