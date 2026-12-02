package pg

import "testing"

func TestNormalizeParams(t *testing.T) {
	if got := normalizeParams(nil); got != nil {
		t.Fatalf("expected nil for empty params, got %v", got)
	}

	in := []any{float64(42), float64(-7), float64(3.5), "abc", true}
	got := normalizeParams(in)
	if v, ok := got[0].(int64); !ok || v != 42 {
		t.Fatalf("expected int64(42), got %T(%v)", got[0], got[0])
	}
	if v, ok := got[1].(int64); !ok || v != -7 {
		t.Fatalf("expected int64(-7), got %T(%v)", got[1], got[1])
	}
	if v, ok := got[2].(float64); !ok || v != 3.5 {
		t.Fatalf("expected float64(3.5), got %T(%v)", got[2], got[2])
	}
	if v, ok := got[3].(string); !ok || v != "abc" {
		t.Fatalf("expected string(abc), got %T(%v)", got[3], got[3])
	}
}
