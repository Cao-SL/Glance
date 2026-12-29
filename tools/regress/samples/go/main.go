package main

import (
	"fmt"
	"strings"

	"example.com/demo/shape"
)

func main() {
	c := shape.Circle{R: 2, Label: "round"}
	var s shape.Shape = c
	fmt.Println(s.Area(), strings.ToUpper(c.Name()))
	b := shape.Biggest([]shape.Circle{c})
	fmt.Println(b.Label)

}
