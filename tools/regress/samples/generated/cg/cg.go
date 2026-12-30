package cg

/*
#cgo pkg-config: shapes zed
#cgo windows,amd64 CFLAGS: -DWIDE=2
#cgo linux darwin CFLAGS: -DWIDE=99
#cgo CPPFLAGS: -DNAME=\"cg\" -include forced.h
#include <shapes.h>
#include <zed.h>
#if WIDE == 2
int wide(int v);
#else
int narrow(int v);
#endif
#ifdef WITH_COLOR
int colored(color_t c);
#endif
struct node { struct node *next; int value; int type; };
enum mode { OFF, ON = 4 };
union num { int i; double d; };
typedef int (*visit)(struct node *n);
int walk(struct node *n, visit v);
void reset(void);
#define LIMIT (1 << 4)
#define TITLE "cg"
#define RATIO 0.5
#define SAME LIMIT
*/
import "C"

import "unsafe"

func Run(s string) error {
	cs := C.CString(s)
	defer C.free(unsafe.Pointer(cs))
	var n C.struct_node
	n._type = C.int(C.LIMIT)
	r, err := C.walk(&n, nil)
	if err != nil && err.Error() != "" {
		return err
	}
	_, err2 := C.reset()
	var m C.enum_mode = C.ON
	var u C.union_num
	size := C.sizeof_struct_node
	p := C.malloc(C.size_t(size))
	text, tail := C.GoString(cs), C.GoStringN(cs, 2)
	raw := C.GoBytes(p, C.int(r))
	area := C.area(C.shape_t{w: 2, h: 3})
	c := C.color_t{red: 1}
	z := C.zed_open(C.FORCED)
	w := C.wide(C.WIDE)
	k := C.colored(c)
	name, title, ratio, same := C.NAME, C.TITLE, C.RATIO, C.SAME
	_, _, _, _, _, _, _, _, _, _, _ = err2, m, u, text, tail, raw, area, z, w, k, name
	_, _, _ = title, ratio, same
	return nil
}
