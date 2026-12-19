package main

import (
	"context"
	"encoding/json"
	"flag"
	"os"
	"time"

	"golang.org/x/exp/slog"

	"gonum.org/v1/plot/vg"
)

func main() {
	flag.Parse()
	os.Exit(execute())
}

var promURL = flag.String("promURL", "http://localhost:9090/", "Prometheus server url")
var resultPath = flag.String("graphPath", "graph.png", "result file path")
var graphConfigPath = flag.String("graphConfig", "graph.json", "graph config file path")
var sampleDuration = flag.Duration("sampleDuration", time.Second*30, "sampling duration")
var graphTimePeriod = flag.Duration("graphTimePeriod", time.Hour*24, "graph time period")
var maxPoints = flag.Int("maxPoints", 11000, "most points per series to ask for; sampleDuration is widened to stay within it (Prometheus refuses over 11000)")
var queryTimeout = flag.Duration("queryTimeout", 10*time.Second, "time limit for the metrics query; long graphTimePeriod needs more")

// queryStep returns step, or the shortest whole-second step that keeps
// period within maxPoints points per series when step would ask for more.
func queryStep(period, step time.Duration, maxPoints int) time.Duration {
	if maxPoints < 2 {
		maxPoints = 2
	}
	intervals := time.Duration(maxPoints - 1)
	if period/step <= intervals {
		return step
	}
	need := (period + intervals - 1) / intervals
	return (need + time.Second - 1) / time.Second * time.Second
}

func execute() int {
	if *sampleDuration <= 0 || *graphTimePeriod <= 0 || *queryTimeout <= 0 {
		slog.Error("sampleDuration, graphTimePeriod and queryTimeout must be positive",
			slog.Duration("sampleDuration", *sampleDuration),
			slog.Duration("graphTimePeriod", *graphTimePeriod),
			slog.Duration("queryTimeout", *queryTimeout))
		return -1
	}
	step := queryStep(*graphTimePeriod, *sampleDuration, *maxPoints)
	if step != *sampleDuration {
		slog.Info("sampleDuration widened to stay within maxPoints",
			slog.Duration("sampleDuration", *sampleDuration),
			slog.Duration("used", step),
			slog.Int("maxPoints", *maxPoints))
	}

	jst, err := time.LoadLocation("Asia/Tokyo")
	if err != nil {
		slog.Error("faiure to load TZ", slog.Any("error", err))
		return -1
	}

	ctx, cancel := context.WithTimeout(context.Background(), *queryTimeout)
	defer cancel()

	conf, err := os.ReadFile(*graphConfigPath)
	if err != nil {
		slog.Error("failure to load graph config file", slog.Any("error", err))
		return -1
	}

	var params GraphConfig
	if err := json.Unmarshal(conf, &params); err != nil {
		slog.Error("failure to parse graph config file", slog.Any("error", err))
		return -1
	}

	now := time.Now()
	//now := time.Unix(1691903795, 0).In(jst)

	matrix, err := getMetrics(ctx, *promURL, now, step, *graphTimePeriod)
	if err != nil {
		slog.Error("failure to load metrics", slog.Any("error", err))
		return -1
	}

	p, err := plotMatrix(matrix, jst, now, step, params)
	if err != nil {
		slog.Error("failure to plot metrics", slog.Any("error", err))
		return -1
	}

	if err := p.Save(16*vg.Inch, 5*vg.Inch, *resultPath); err != nil {
		slog.Error("failure to save graph file", slog.Any("error", err))
		return -1
	}

	return 0
}
