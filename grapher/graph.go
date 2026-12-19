package main

import (
	"fmt"
	"math"
	"time"

	"github.com/prometheus/common/model"
	"go-hep.org/x/hep/hplot"
	"golang.org/x/exp/slog"
	"gonum.org/v1/plot"
	"gonum.org/v1/plot/plotter"
	"gonum.org/v1/plot/vg"
	"gonum.org/v1/plot/vg/draw"
)

func plotMatrix(matrix model.Matrix, loc *time.Location, updatedAt time.Time, step time.Duration, params GraphConfig) (*plot.Plot, error) {

	plotter.DefaultLineStyle.Width = vg.Points(0.7)
	p := plot.New()

	p.Add(plotter.NewGrid())
	p.Add(hplot.HLine(0, nil, nil))
	p.Title.Text = "Power Frequency Differences(10mins median) at " + updatedAt.In(loc).Format("Monday, 2 January, 2006 3:04 PM")

	p.X.Tick.Marker = plot.TickerFunc(xTicks(loc))

	/*
		p.X.Tick.Marker = plot.TimeTicks{
			Format: "2006-01-02\n15:04 -0700",
			Time: func(t float64) time.Time {
				return time.Unix(int64(t), 0).In(loc)
			},
		}
	*/
	p.Y.Label.Text = "Hz"
	p.Y.Tick.Marker = plot.TickerFunc(yTicks)

	for _, sample := range matrix {

		graphParams, ok := params[sample.Metric["place"]]
		if !ok {
			continue
		}

		// check color format
		func() {
			defer func() {
				if r := recover(); r != nil {
					slog.Warn("invalid color format",
						slog.String("color", string(graphParams.Color)),
						slog.String("place", string(sample.Metric["place"])),
					)
					// fallback color
					graphParams.Color = HexColorCode("#000000")
				}
			}()
			graphParams.Color.RGBA()
		}()

		pts := make(plotter.XYs, len(sample.Values))

		for i, v := range sample.Values {
			pts[i].X = float64(v.Timestamp.Unix())
			pts[i].Y = float64(v.Value) - graphParams.Origin
		}

		// A missing point means no sample within the 10 minutes before it, so
		// the line is cut there instead of bridging the gap.
		for _, seg := range splitAtGaps(pts, 1.5*step.Seconds()) {
			if len(seg) == 1 {
				// a lone point has no line to draw; mark it with a dot
				dot, err := plotter.NewScatter(seg)
				if err != nil {
					return nil, fmt.Errorf("error creating point: %w", err)
				}
				dot.GlyphStyle.Color = graphParams.Color
				dot.GlyphStyle.Shape = draw.CircleGlyph{}
				dot.GlyphStyle.Radius = vg.Points(1)
				p.Add(dot)
				continue
			}
			line, err := plotter.NewLine(seg)
			if err != nil {
				return nil, fmt.Errorf("error creating line: %w", err)
			}
			line.Color = graphParams.Color
			p.Add(line)
		}
		legendLine := &plotter.Line{LineStyle: plotter.DefaultLineStyle}
		legendLine.Color = graphParams.Color
		p.Legend.Add(graphParams.Legend, legendLine)
	}

	return p, nil
}

// splitAtGaps splits pts, sorted by X, into runs whose neighbours are at most
// maxGap apart. Points with a NaN or infinite Y are dropped and also end a run,
// since plotter.NewLine refuses them.
func splitAtGaps(pts plotter.XYs, maxGap float64) []plotter.XYs {
	var segs []plotter.XYs
	var cur plotter.XYs
	flush := func() {
		if len(cur) > 0 {
			segs = append(segs, cur)
			cur = nil
		}
	}
	for _, pt := range pts {
		if math.IsNaN(pt.Y) || math.IsInf(pt.Y, 0) {
			flush()
			continue
		}
		if len(cur) > 0 && pt.X-cur[len(cur)-1].X > maxGap {
			flush()
		}
		cur = append(cur, pt)
	}
	flush()
	return segs
}

// xTickSteps are the X tick intervals to choose from. Those under a day divide
// a day evenly, so ticks counted from midnight land on the same clock times
// every day.
var xTickSteps = []time.Duration{
	10 * time.Minute, 15 * time.Minute, 30 * time.Minute,
	time.Hour, 2 * time.Hour, 3 * time.Hour, 6 * time.Hour, 12 * time.Hour,
	24 * time.Hour, 48 * time.Hour, 7 * 24 * time.Hour,
}

// maxXTicks is the most X ticks the graph should get; the labels are two
// lines wide and start to overlap beyond this on a 16-inch graph.
const maxXTicks = 12

// xTickStep picks the finest interval from xTickSteps that keeps span within
// maxXTicks intervals, or whole weeks for spans past the table.
func xTickStep(span time.Duration) time.Duration {
	for _, s := range xTickSteps {
		if span/s <= maxXTicks {
			return s
		}
	}
	week := 7 * 24 * time.Hour
	weeks := (span/week + maxXTicks - 1) / maxXTicks
	return weeks * week
}

// xTicks returns a ticker that puts ticks at multiples of xTickStep counted
// from local midnight of the first day, so a 2-hour step always lands on even
// hours.
func xTicks(loc *time.Location) func(min, max float64) []plot.Tick {
	return func(min, max float64) []plot.Tick {
		ticks := []plot.Tick{}
		if math.IsNaN(min) || math.IsNaN(max) || math.IsInf(min, 0) || math.IsInf(max, 0) || min > max {
			return ticks
		}
		tmin := time.Unix(int64(math.Ceil(min)), 0).In(loc)
		tmax := time.Unix(int64(math.Floor(max)), 0).In(loc)
		step := xTickStep(tmax.Sub(tmin))
		next := func(t time.Time) time.Time {
			if step%(24*time.Hour) == 0 {
				return t.AddDate(0, 0, int(step/(24*time.Hour)))
			}
			return t.Add(step)
		}
		for t := time.Date(tmin.Year(), tmin.Month(), tmin.Day(), 0, 0, 0, 0, loc); !t.After(tmax); t = next(t) {
			if t.Before(tmin) {
				continue
			}
			ticks = append(ticks, plot.Tick{Value: float64(t.Unix()), Label: t.Format("2006-01-02\n15:04 -0700")})
		}
		return ticks
	}
}

// minYTickStep is the finest Y tick step. Labels have 4 decimals, so a finer
// step would print the same label twice.
const minYTickStep = 0.0001

// yTicks puts about 10 ticks on round values (1, 2 or 5 times a power of 10)
// between min and max. The step never drops below minYTickStep, so a flat or
// very narrow range still ends the loop.
func yTicks(min, max float64) []plot.Tick {
	ticks := []plot.Tick{}
	if math.IsNaN(min) || math.IsNaN(max) || math.IsInf(min, 0) || math.IsInf(max, 0) || min > max {
		return ticks
	}
	step := niceStep((max - min) / 10)
	for k := math.Ceil(min / step); k*step <= max+step*1e-9; k++ {
		v := k * step
		if v == 0 {
			v = 0 // turn -0 into +0 so the label reads "+0.0000"
		}
		ticks = append(ticks, plot.Tick{Value: v, Label: fmt.Sprintf("%+.4f", v)})
	}
	return ticks
}

// niceStep returns a step of 1, 2 or 5 times a power of 10 near raw: the
// smallest one that is at least 0.7*raw, so a range split by raw*10 gets
// about 7 to 15 ticks. It is never below minYTickStep.
func niceStep(raw float64) float64 {
	target := raw * 0.7
	if !(target > minYTickStep) { // also catches NaN
		return minYTickStep
	}
	mag := math.Pow(10, math.Floor(math.Log10(target)))
	for _, m := range []float64{1, 2, 5} {
		if s := m * mag; s >= target*(1-1e-9) {
			return s
		}
	}
	return 10 * mag
}
