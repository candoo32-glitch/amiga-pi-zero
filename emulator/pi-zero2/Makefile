# Isolated 32-bit Raspberry Pi Zero 2 W target. Run make from this directory.
CIRCLEHOME ?= ../../../circle-upstream
PROJECTROOT := ../..
RASPPI := 3
AARCH := 32
CORE_BUILD_DIR := build-zero2
TARGET := kernel8-32

include ../pi/Makefile
CPPFLAGS += -I$(PROJECTROOT)/emulator/pi
CPPFLAGS += -DAMIGA_ZERO2_MULTICORE_VIDEO
