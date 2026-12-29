package shape

import "math"

// Shape is a thing with an area.
type Shape interface {
	Area() float64
	Name() string
}

type Circle struct {
	R     float64
	Label string
}

func (c Circle) Area() float64 { return math.Pi * c.R * c.R }
func (c Circle) Name() string  { return c.Label }

func Biggest[T Shape](items []T) T {
	best := items[0]
	for _, it := range items {
		if it.Area() > best.Area() {
			best = it
		}
	}
	return best
}
