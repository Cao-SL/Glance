package main

import (
	"fmt"

	"demo/shape"
)

func run(s shape.Scaler) int { return s.Scale(2) }

func main() {
	b := shape.New(3)
	b.Width = 4
	fmt.Println(run(b), b.Scale(1), b.Depth(), b.Base.Width)
}
