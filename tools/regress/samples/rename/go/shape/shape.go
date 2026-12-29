package shape

import "fmt"

type Scaler interface{ Scale(f int) int }

type Base struct{ Width int }

func (b *Base) Scale(f int) int { return b.Width * f }

type Box struct {
	Base
	depth int
}

func New(w int) *Box { return &Box{Base: Base{Width: w}, depth: 1} }

func (b *Box) Depth() int { return b.depth }

func helper(b *Box) { fmt.Println(b.Base.Width, b.Depth()) }

func (b *Box) String() string { helper(b); return "box" }
