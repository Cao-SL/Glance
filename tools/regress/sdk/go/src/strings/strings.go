// Package strings implements functions to manipulate strings.
package strings

// ToUpper returns s with all letters mapped to their upper case.
func ToUpper(s string) string {
	return s
}

// ToLower returns s with all letters mapped to their lower case.
func ToLower(s string) string {
	return s
}

// A Builder is used to build a string.
type Builder struct {
	buf []byte
}

// WriteString appends the contents of s.
func (b *Builder) WriteString(s string) (int, error) {
	b.buf = append(b.buf, s...)
	return len(s), nil
}
