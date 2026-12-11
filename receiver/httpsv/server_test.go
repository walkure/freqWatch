package httpsv

import (
	"testing"
)

func Test_listenerFromEnv(t *testing.T) {
	tests := []struct {
		name    string
		listen  string
		port    string
		want    string
		wantErr bool
	}{
		{"defaults", "", "", ":8080", false},
		{"port only", "", "8119", ":8119", false},
		{"listen and port", "127.0.0.1", "8119", "127.0.0.1:8119", false},
		{"listen only", "127.0.0.1", "", "127.0.0.1:8080", false},
		{"port 0", "", "0", "", true},
		{"port too large", "", "114514", "", true},
		{"port negative", "", "-1", "", true},
		{"port typo", "", "81l9", "", true},
		{"port with space", "", " 8119", "", true},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			t.Setenv("LISTEN", tt.listen)
			t.Setenv("PORT", tt.port)
			got, err := listenerFromEnv("", 8080)
			if (err != nil) != tt.wantErr {
				t.Fatalf("listenerFromEnv() = %q, err %v; wantErr %v", got, err, tt.wantErr)
			}
			if got != tt.want {
				t.Errorf("listenerFromEnv() = %q, want %q", got, tt.want)
			}
		})
	}
}

func Test_bufferSizeFromEnv(t *testing.T) {
	tests := []struct {
		name    string
		env     string
		want    int
		wantErr bool
	}{
		{"unset", "", 13, false},
		{"set", "1200", 1200, false},
		{"zero", "0", 0, true},
		{"negative", "-5", 0, true},
		{"not a number", "1200x", 0, true},
		{"float", "12.5", 0, true},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			t.Setenv("TEST_BUFFER", tt.env)
			got, err := bufferSizeFromEnv(13, "TEST_BUFFER")
			if (err != nil) != tt.wantErr {
				t.Fatalf("bufferSizeFromEnv() = %d, err %v; wantErr %v", got, err, tt.wantErr)
			}
			if got != tt.want {
				t.Errorf("bufferSizeFromEnv() = %d, want %d", got, tt.want)
			}
		})
	}
}

func Test_metricsPathFromEnv(t *testing.T) {
	tests := []struct {
		name    string
		env     string
		want    string
		wantErr bool
	}{
		{"unset", "", "/metrics", false},
		{"custom", "/om", "/om", false},
		{"no leading slash", "metrics", "", true},
		{"collides with /dump", "/dump", "", true},
		{"collides with /ws", "/ws", "", true},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			t.Setenv("METRICS_PATH", tt.env)
			got, err := metricsPathFromEnv()
			if (err != nil) != tt.wantErr {
				t.Fatalf("metricsPathFromEnv() = %q, err %v; wantErr %v", got, err, tt.wantErr)
			}
			if got != tt.want {
				t.Errorf("metricsPathFromEnv() = %q, want %q", got, tt.want)
			}
		})
	}
}
