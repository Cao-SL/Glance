package native

/*
#include "point.h"
static int twice(int v) { return 2 * v; }
#define LIMIT 10
*/
import "C"

func Norm(x int) int {
	var p C.point
	p.x = C.int(x)
	return int(C.norm(p)) + int(C.twice(p.y)) + C.LIMIT
}
