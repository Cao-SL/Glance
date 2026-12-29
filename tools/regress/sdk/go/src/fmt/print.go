// Package fmt implements formatted I/O.
package fmt

// Println formats using the default formats and writes to standard output.
func Println(a ...any) (n int, err error) {
	return 0, nil
}

// Sprintf formats according to a format specifier and returns the string.
func Sprintf(format string, a ...any) string {
	return format
}
