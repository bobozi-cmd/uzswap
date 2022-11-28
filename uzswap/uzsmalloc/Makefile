target  = libuzsmalloc.so
cc      = g++
LDFLAGS = -shared -fPIC
LIBS    = -ldl -lz -lpthread

all: $(target)

$(target): uzsmalloc.cc alloc.h alloc.cc
	$(cc) -w $(LDFLAGS) $(filter-out %.h,$^) -o $@ $(LIBS)

clean:
	rm -rf *.so *.o