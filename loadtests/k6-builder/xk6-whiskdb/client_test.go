package whiskdb

import (
	"encoding/binary"
	"net"
	"testing"
)

func TestEncodeAndSkipSQLValue(t *testing.T) {
	var buf []byte
	vals := []any{nil, int64(42), float64(100), 3.14, true, false, "hello", []byte{1, 2, 3}}
	for _, v := range vals {
		var err error
		buf, err = encodeSQLValue(buf, v)
		if err != nil {
			t.Fatalf("encodeSQLValue(%v): %v", v, err)
		}
	}

	off := 0
	for i := range vals {
		var err error
		off, err = skipSQLValue(buf, off)
		if err != nil {
			t.Fatalf("skipSQLValue index %d: %v", i, err)
		}
	}
	if off != len(buf) {
		t.Fatalf("expected final offset %d, got %d", len(buf), off)
	}
}

func TestMockRoundTripSqlAndCall(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer ln.Close()

	done := make(chan struct{})
	go func() {
		defer close(done)
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()

		for i := 0; i < 2; i++ {
			var hdr [4]byte
			if _, err := conn.Read(hdr[:]); err != nil {
				return
			}
			frameLen := binary.BigEndian.Uint32(hdr[:])
			req := make([]byte, frameLen)
			readN := 0
			for readN < int(frameLen) {
				n, err := conn.Read(req[readN:])
				if err != nil {
					return
				}
				readN += n
			}

			var payload []byte
			if req[0] == opSqlQuery {
				payload = binary.LittleEndian.AppendUint32(payload, 1)
				payload = binary.LittleEndian.AppendUint32(payload, 2)
				payload = append(payload, "id"...)
				payload = binary.LittleEndian.AppendUint32(payload, 1)
				payload = append(payload, 1)
				payload = binary.LittleEndian.AppendUint64(payload, 99)
				payload = binary.LittleEndian.AppendUint64(payload, 0)
			} else if req[0] == opWhiskCall {
				resJSON := `{"ok":true}`
				payload = binary.BigEndian.AppendUint32(payload, uint32(len(resJSON)))
				payload = append(payload, resJSON...)
				payload = binary.BigEndian.AppendUint64(payload, 500)
			}

			var resp []byte
			resp = binary.BigEndian.AppendUint32(resp, uint32(10+len(payload)))
			resp = binary.BigEndian.AppendUint16(resp, 0)
			resp = binary.BigEndian.AppendUint64(resp, 42)
			resp = append(resp, payload...)
			_, _ = conn.Write(resp)
		}
	}()

	c, err := NewClient(ln.Addr().String())
	if err != nil {
		t.Fatalf("NewClient: %v", err)
	}
	defer c.Close()

	sr := c.Sql("SELECT id FROM t WHERE id = ?1", []any{float64(99)})
	if !sr.Ok || sr.RowCount != 1 || sr.ExecUs != 42 {
		t.Fatalf("unexpected SqlResult: %+v", sr)
	}

	cr := c.Call("mod", "fn", `{"id":99}`)
	if !cr.Ok || cr.Result != `{"ok":true}` || cr.FuelUsed != 500 {
		t.Fatalf("unexpected CallResult: %+v", cr)
	}

	<-done
}
