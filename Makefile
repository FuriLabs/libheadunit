CC = gcc

PREFIX ?= /usr
TRIPLET ?= $(shell $(CC) -dumpmachine)
LIBDIR ?= $(PREFIX)/lib/$(TRIPLET)
INCLUDEDIR ?= $(PREFIX)/include

CFLAGS = $(shell pkg-config --cflags glib-2.0 libusb-1.0 openssl libprotobuf-c) -Iinclude -Ibuild
LDFLAGS = $(shell pkg-config --libs glib-2.0 libusb-1.0 openssl libprotobuf-c)

TARGET = libheadunit.so
SONAME = $(TARGET).0
LIBRARY = $(TARGET).1.0.0

SCHEMA = src/backends/aa/schema/aa_control.proto
GENERATED = build/aa_control.pb-c.c build/aa_control.pb-c.h

BACKEND_AA = \
	src/backends/aa/aa_frame.c \
	src/backends/aa/aa_phone.c \
	src/backends/aa/aa_services.c \
	src/backends/aa/aa_receiver.c \
	src/backends/aa/aa_tls.c \
	src/backends/aa/aa_utils.c \
	src/backends/aa/aa_wireless.c \
	src/backends/aa/aoap.c

SOURCES = \
	src/headunit.c \
	src/headunit_h264.c \
	src/headunit_transport_fd.c \
	src/headunit_transport_usb.c \
	src/headunit_usb_detection.c \
	$(BACKEND_AA)

OBJECTS = $(SOURCES:src/%.c=build/%.o) build/aa_control.pb-c.o
HEADERS = $(wildcard include/*.h include/private/*.h include/aa/*.h src/backends/aa/*.h)

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(LIBRARY)
	ln -sfn $(LIBRARY) $(SONAME)
	ln -sfn $(SONAME) $(TARGET)

$(LIBRARY): $(OBJECTS)
	$(CC) -shared -Wl,-soname,$(SONAME) -o $@ $^ $(LDFLAGS)

$(GENERATED) &: $(SCHEMA)
	mkdir -p build
	protoc --c_out=build -I$(dir $(SCHEMA)) $(SCHEMA)

build/%.o: src/%.c $(HEADERS) build/aa_control.pb-c.h
	mkdir -p $(@D)
	$(CC) $(CFLAGS) -pthread -fPIC -c -o $@ $<

build/aa_control.pb-c.o: $(GENERATED)
	$(CC) $(CFLAGS) -pthread -fPIC -c -o $@ $<

install: all
	install -Dm755 $(LIBRARY) $(DESTDIR)$(LIBDIR)/$(LIBRARY)
	ln -sfn $(LIBRARY) $(DESTDIR)$(LIBDIR)/$(SONAME)
	ln -sfn $(SONAME) $(DESTDIR)$(LIBDIR)/$(TARGET)
	install -Dm644 include/headunit.h $(DESTDIR)$(INCLUDEDIR)/headunit.h
	install -Dm644 data/libheadunit.pc $(DESTDIR)$(LIBDIR)/pkgconfig/libheadunit.pc
	sed -i -e 's|^prefix=.*|prefix=$(PREFIX)|' \
		-e 's|^libdir=.*|libdir=$(LIBDIR)|' \
		-e 's|^includedir=.*|includedir=$(INCLUDEDIR)|' \
		$(DESTDIR)$(LIBDIR)/pkgconfig/libheadunit.pc

uninstall:
	rm -f $(addprefix $(DESTDIR)$(LIBDIR)/,$(TARGET) $(SONAME) $(LIBRARY) pkgconfig/libheadunit.pc)
	rm -f $(DESTDIR)$(INCLUDEDIR)/headunit.h

clean:
	rm -rf build $(TARGET) $(SONAME) $(LIBRARY)
