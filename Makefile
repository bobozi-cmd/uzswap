target  = libuzsmalloc.so
cc      = g++
LDFLAGS = -shared -fPIC
LIBS    = -ldl -lz -lpthread

all: $(target)

$(target): ./src/uzsmain.cc ./src/uzsmain.h ./src/uzsmalloc.cc ./src/uzsmalloc.h
		$(cc) -w -g $(LDFLAGS) $(filter-out %.h,$^) -o $@ $(LIBS)

clean:
		rm -rf *.so *.o uzswap_*
