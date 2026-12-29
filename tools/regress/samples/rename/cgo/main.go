package main

/*
#include "lib.h"
static int add(int a, int b) { return a + b; }
extern int scale(int v);
*/
import "C"

import "fmt"

func add(a int) int { return a + 1 }

//export scale
func scale(v C.int) C.int { return v * 2 }

func main() {
	n := C.add(1, C.int(add(2)))
	var it C.item_t
	it.count = n
	fmt.Println(n, it.count, C.lib_sum(1), scale(3), C.CString("x"))
}
