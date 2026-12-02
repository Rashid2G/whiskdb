package spacetimedb

import (
	"encoding/binary"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/gorilla/websocket"
)

func buildInitialConnectionFrame(tok string) []byte {
	var b []byte
	b = append(b, compressionNone)
	b = append(b, serverMsgInitialConnection)
	b = append(b, make([]byte, 32)...) // Identity
	b = append(b, make([]byte, 16)...) // ConnectionId
	b = appendBsatnString(b, tok)
	return b
}

func buildOneOffQueryOkFrame(reqID uint32, table string, rowCount int, rowWidth uint16) []byte {
	var b []byte
	b = append(b, compressionNone)
	b = append(b, serverMsgOneOffQueryResult)
	b = binary.LittleEndian.AppendUint32(b, reqID)
	b = append(b, 0x00) // Ok(QueryRows)
	b = binary.LittleEndian.AppendUint32(b, 1) // 1 table
	b = appendBsatnString(b, table)
	b = append(b, rowSizeHintFixedSize)
	b = binary.LittleEndian.AppendUint16(b, rowWidth)
	rowsData := make([]byte, rowCount*int(rowWidth))
	b = appendBsatnBytes(b, rowsData)
	return b
}

func buildReducerResultOkEmptyFrame(reqID uint32) []byte {
	var b []byte
	b = append(b, compressionNone)
	b = append(b, serverMsgReducerResult)
	b = binary.LittleEndian.AppendUint32(b, reqID)
	b = binary.LittleEndian.AppendUint64(b, 123456789) // timestamp
	b = append(b, reducerOutcomeOkEmpty)
	return b
}

func buildReducerResultErrFrame(reqID uint32, errMsg string) []byte {
	var b []byte
	b = append(b, compressionNone)
	b = append(b, serverMsgReducerResult)
	b = binary.LittleEndian.AppendUint32(b, reqID)
	b = binary.LittleEndian.AppendUint64(b, 123456789)
	b = append(b, reducerOutcomeErr)
	inner := appendBsatnString(nil, errMsg)
	b = appendBsatnBytes(b, inner)
	return b
}

func buildProcedureResultFrame(reqID uint32, isOk bool, jsonStr string, execUs int64) []byte {
	var b []byte
	b = append(b, compressionNone)
	b = append(b, serverMsgProcedureResult)
	b = append(b, procedureStatusReturned)

	var inner []byte
	if isOk {
		inner = append(inner, 0x00)
	} else {
		inner = append(inner, 0x01)
	}
	inner = appendBsatnString(inner, jsonStr)
	b = appendBsatnBytes(b, inner)

	b = binary.LittleEndian.AppendUint64(b, 999999)       // timestamp
	b = binary.LittleEndian.AppendUint64(b, uint64(execUs)) // total_host_execution_duration
	b = binary.LittleEndian.AppendUint32(b, reqID)          // request_id LAST per v2.rs!
	return b
}

func TestEncodeArgsBSATN(t *testing.T) {
	encoded, err := encodeArgsBSATN([]any{
		float64(42),
		"hello",
		true,
		map[string]any{"type": "u32", "value": float64(7)},
	})
	if err != nil {
		t.Fatalf("encodeArgsBSATN: %v", err)
	}
	// 8 (i64) + 4+5 (str) + 1 (bool) + 4 (u32) = 22 bytes
	if len(encoded) != 22 {
		t.Fatalf("expected 22 bytes, got %d", len(encoded))
	}
	if v := int64(binary.LittleEndian.Uint64(encoded[0:8])); v != 42 {
		t.Fatalf("expected i64=42, got %d", v)
	}
	s, off, err := readBsatnString(encoded, 8)
	if err != nil || s != "hello" || off != 17 {
		t.Fatalf("readBsatnString failed: s=%q off=%d err=%v", s, off, err)
	}
	if encoded[17] != 1 {
		t.Fatalf("expected bool=1, got %d", encoded[17])
	}
	if u := binary.LittleEndian.Uint32(encoded[18:22]); u != 7 {
		t.Fatalf("expected u32=7, got %d", u)
	}
}

func TestMockWebSocketV2RoundTrips(t *testing.T) {
	upgrader := websocket.Upgrader{
		Subprotocols: []string{wsSubprotocolV2BSATN},
	}

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("Authorization") != "Bearer test-jwt" {
			http.Error(w, "missing auth", http.StatusUnauthorized)
			return
		}
		conn, err := upgrader.Upgrade(w, r, nil)
		if err != nil {
			t.Errorf("upgrade failed: %v", err)
			return
		}
		defer conn.Close()

		if err := conn.WriteMessage(websocket.BinaryMessage, buildInitialConnectionFrame("test-jwt")); err != nil {
			return
		}

		for {
			_, msg, err := conn.ReadMessage()
			if err != nil {
				return
			}
			switch msg[0] {
			case clientMsgOneOffQuery:
				reqID := binary.LittleEndian.Uint32(msg[1:5])
				sql, _, err := readBsatnString(msg, 5)
				if err != nil || !strings.Contains(sql, "SELECT") {
					t.Errorf("unexpected OneOffQuery sql=%q err=%v", sql, err)
				}
				_ = conn.WriteMessage(websocket.BinaryMessage, buildOneOffQueryOkFrame(reqID, "accounts", 3, 16))
			case clientMsgCallReducer:
				reqID := binary.LittleEndian.Uint32(msg[1:5])
				if msg[5] != 0x00 {
					t.Errorf("expected flags=0, got %d", msg[5])
				}
				name, off, err := readBsatnString(msg, 6)
				if err != nil {
					t.Errorf("read reducer name: %v", err)
					return
				}
				_, _, err = readBsatnBytes(msg, off)
				if err != nil {
					t.Errorf("read reducer args: %v", err)
					return
				}
				if name == "fail_red" {
					_ = conn.WriteMessage(websocket.BinaryMessage, buildReducerResultErrFrame(reqID, "insufficient stock"))
				} else {
					_ = conn.WriteMessage(websocket.BinaryMessage, buildReducerResultOkEmptyFrame(reqID))
				}
			case clientMsgCallProcedure:
				reqID := binary.LittleEndian.Uint32(msg[1:5])
				name, _, err := readBsatnString(msg, 6)
				if err != nil {
					t.Errorf("read procedure name: %v", err)
					return
				}
				if name == "proc_err" {
					_ = conn.WriteMessage(websocket.BinaryMessage, buildProcedureResultFrame(reqID, false, "not found", 150))
				} else {
					_ = conn.WriteMessage(websocket.BinaryMessage, buildProcedureResultFrame(reqID, true, `{"rows":5}`, 321))
				}
			}
		}
	}))
	defer srv.Close()

	wsURL := "ws" + strings.TrimPrefix(srv.URL, "http") + "/v1/database/bench/subscribe?compression=None"
	c, err := NewClient(wsURL, "test-jwt")
	if err != nil {
		t.Fatalf("NewClient: %v", err)
	}
	defer c.Close()

	qr := c.OneOffQuery("SELECT id FROM accounts WHERE id = 1")
	if !qr.Ok || qr.RowCount != 3 {
		t.Fatalf("unexpected OneOffQuery result: %+v", qr)
	}

	rr := c.CallReducer("execute_flash_order", []any{float64(1), float64(2)})
	if !rr.Ok {
		t.Fatalf("expected reducer ok, got %+v", rr)
	}

	rrErr := c.CallReducer("fail_red", []any{float64(1)})
	if rrErr.Ok || rrErr.Error != "insufficient stock" {
		t.Fatalf("expected reducer err, got %+v", rrErr)
	}

	pr := c.CallProcedure("tenant_billing_summary", []any{float64(77)})
	if !pr.Ok || pr.Result != `{"rows":5}` || pr.ExecUs != 321 {
		t.Fatalf("unexpected CallProcedure result: %+v", pr)
	}

	prErr := c.CallProcedure("proc_err", []any{float64(999)})
	if prErr.Ok || prErr.Error != "not found" {
		t.Fatalf("expected CallProcedure err, got %+v", prErr)
	}
}
