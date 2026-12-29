// Package builtin documents the predeclared identifiers.
package builtin

type bool bool

const (
	true  = 0 == 0
	false = 0 != 0
)

type string string
type int int
type float64 float64
type rune = int32
type int32 int32
type byte = uint8
type uint8 uint8
type any = interface{}

var nil Type

type Type int

// The error built-in interface type.
type error interface {
	Error() string
}

// The append built-in function appends elements to the end of a slice.
func append(slice []Type, elems ...Type) []Type

// The len built-in function returns the length of v.
func len(v Type) int
