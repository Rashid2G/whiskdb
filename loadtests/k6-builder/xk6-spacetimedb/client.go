package spacetimedb

import (
	"bytes"
	"compress/gzip"
	"encoding/binary"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"sync"
	"sync/atomic"
	"time"

	"github.com/gorilla/websocket"
)

const (
	wsSubprotocolV2BSATN = "v2.bsatn.spacetimedb"

	// ClientMessage enum tags (crates/client-api-messages/src/websocket/v2.rs)
	clientMsgSubscribe      byte = 0x00
	clientMsgUnsubscribe    byte = 0x01
	clientMsgOneOffQuery    byte = 0x02
	clientMsgCallReducer    byte = 0x03
	clientMsgCallProcedure  byte = 0x04
	clientMsgSubscribeBatch byte = 0x05

	// ServerMessage enum tags (v2.rs)
	serverMsgInitialConnection     byte = 0x00
	serverMsgSubscribeApplied      byte = 0x01
	serverMsgUnsubscribeApplied    byte = 0x02
	serverMsgSubscriptionError     byte = 0x03
	serverMsgTransactionUpdate     byte = 0x04
	serverMsgOneOffQueryResult     byte = 0x05
	serverMsgReducerResult         byte = 0x06
	serverMsgProcedureResult       byte = 0x07
	serverMsgSubscribeBatchApplied byte = 0x08

	// Compression header tags (common.rs)
	compressionNone   byte = 0x00
	compressionBrotli byte = 0x01
	compressionGzip   byte = 0x02

	// ReducerOutcome enum tags (v2.rs)
	reducerOutcomeOk            byte = 0x00
	reducerOutcomeOkEmpty       byte = 0x01
	reducerOutcomeErr           byte = 0x02
	reducerOutcomeInternalError byte = 0x03

	// ProcedureStatus enum tags (v2.rs)
	procedureStatusReturned      byte = 0x00
	procedureStatusInternalError byte = 0x01

	// RowSizeHint enum tags (common.rs)
	rowSizeHintFixedSize  byte = 0x00
	rowSizeHintRowOffsets byte = 0x01
)

type QueryResult struct {
	Ok         bool    `js:"ok"`
	DurationMs float64 `js:"durationMs"`
	RowCount   uint32  `js:"rowCount"`
	Error      string  `js:"error"`
}

type CallResult struct {
	Ok         bool    `js:"ok"`
	ExecUs     int64   `js:"execUs"`
	DurationMs float64 `js:"durationMs"`
	Result     string  `js:"result"`
	Error      string  `js:"error"`
}

type Client struct {
	wsURL      string
	token      string
	mu         sync.Mutex
	conn       *websocket.Conn
	nextReqID  atomic.Uint32
	identity   [32]byte
	connID     [16]byte
	handshakeT string
}

func NewClient(wsURL string, token string) (*Client, error) {
	c := &Client{
		wsURL: wsURL,
		token: token,
	}
	if err := c.dial(); err != nil {
		return nil, err
	}
	return c, nil
}

func (c *Client) dial() error {
	if c.conn != nil {
		_ = c.conn.Close()
		c.conn = nil
	}

	headers := http.Header{}
	if c.token != "" {
		headers.Set("Authorization", "Bearer "+c.token)
	}

	dialer := websocket.Dialer{
		Subprotocols:     []string{wsSubprotocolV2BSATN},
		HandshakeTimeout: 10 * time.Second,
		ReadBufferSize:   64 * 1024,
		WriteBufferSize:  64 * 1024,
	}
	conn, resp, err := dialer.Dial(c.wsURL, headers)
	if err != nil {
		if resp != nil {
			body, _ := io.ReadAll(io.LimitReader(resp.Body, 512))
			_ = resp.Body.Close()
			return fmt.Errorf("websocket dial %s failed (status %d): %w (%s)", c.wsURL, resp.StatusCode, err, string(body))
		}
		return fmt.Errorf("websocket dial %s failed: %w", c.wsURL, err)
	}
	if resp != nil && resp.Body != nil {
		_ = resp.Body.Close()
	}

	if tc, ok := conn.NetConn().(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
		_ = tc.SetKeepAlive(true)
	}

	if conn.Subprotocol() != wsSubprotocolV2BSATN {
		_ = conn.Close()
		return fmt.Errorf("unexpected subprotocol %q (expected %q)", conn.Subprotocol(), wsSubprotocolV2BSATN)
	}

	_ = conn.SetReadDeadline(time.Now().Add(15 * time.Second))
	msgType, raw, err := conn.ReadMessage()
	if err != nil {
		_ = conn.Close()
		return fmt.Errorf("reading InitialConnection: %w", err)
	}
	if msgType != websocket.BinaryMessage {
		_ = conn.Close()
		return fmt.Errorf("expected binary InitialConnection frame, got type %d", msgType)
	}
	payload, err := unwrapServerFrame(raw)
	if err != nil {
		_ = conn.Close()
		return err
	}
	if len(payload) < 1+32+16+4 || payload[0] != serverMsgInitialConnection {
		_ = conn.Close()
		return fmt.Errorf("expected InitialConnection (0x00), got tag=0x%02x len=%d", payload[0], len(payload))
	}
	copy(c.identity[:], payload[1:33])
	copy(c.connID[:], payload[33:49])
	tok, _, err := readBsatnString(payload, 49)
	if err != nil {
		_ = conn.Close()
		return fmt.Errorf("decoding InitialConnection token: %w", err)
	}
	c.handshakeT = tok
	c.conn = conn
	return nil
}

func (c *Client) Close() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.conn != nil {
		err := c.conn.Close()
		c.conn = nil
		return err
	}
	return nil
}

func unwrapServerFrame(raw []byte) ([]byte, error) {
	if len(raw) < 2 {
		return nil, fmt.Errorf("short server frame (%d bytes)", len(raw))
	}
	switch raw[0] {
	case compressionNone:
		return raw[1:], nil
	case compressionGzip:
		r, err := gzip.NewReader(bytes.NewReader(raw[1:]))
		if err != nil {
			return nil, fmt.Errorf("gzip reader: %w", err)
		}
		defer r.Close()
		out, err := io.ReadAll(r)
		if err != nil {
			return nil, fmt.Errorf("gzip decompress: %w", err)
		}
		return out, nil
	case compressionBrotli:
		return nil, fmt.Errorf("unexpected brotli-compressed frame; connect with compression=None")
	default:
		return nil, fmt.Errorf("unknown server frame compression tag: 0x%02x", raw[0])
	}
}

func appendBsatnString(b []byte, s string) []byte {
	b = binary.LittleEndian.AppendUint32(b, uint32(len(s)))
	return append(b, s...)
}

func appendBsatnBytes(b []byte, data []byte) []byte {
	b = binary.LittleEndian.AppendUint32(b, uint32(len(data)))
	return append(b, data...)
}

func readBsatnString(buf []byte, off int) (string, int, error) {
	if off+4 > len(buf) {
		return "", 0, fmt.Errorf("truncated string length at %d", off)
	}
	n := int(binary.LittleEndian.Uint32(buf[off : off+4]))
	off += 4
	if n < 0 || off+n > len(buf) {
		return "", 0, fmt.Errorf("truncated string data (%d bytes at %d, len=%d)", n, off, len(buf))
	}
	return string(buf[off : off+n]), off + n, nil
}

func readBsatnBytes(buf []byte, off int) ([]byte, int, error) {
	if off+4 > len(buf) {
		return nil, 0, fmt.Errorf("truncated bytes length at %d", off)
	}
	n := int(binary.LittleEndian.Uint32(buf[off : off+4]))
	off += 4
	if n < 0 || off+n > len(buf) {
		return nil, 0, fmt.Errorf("truncated bytes data (%d bytes at %d, len=%d)", n, off, len(buf))
	}
	return buf[off : off+n], off + n, nil
}

func asInt64(v any) (int64, error) {
	switch x := v.(type) {
	case int:
		return int64(x), nil
	case int64:
		return x, nil
	case uint64:
		return int64(x), nil
	case float64:
		return int64(x), nil
	default:
		return 0, fmt.Errorf("expected integer, got %T", v)
	}
}

func encodeBsatnValue(b []byte, v any) ([]byte, error) {
	switch x := v.(type) {
	case int:
		return binary.LittleEndian.AppendUint64(b, uint64(int64(x))), nil
	case int64:
		return binary.LittleEndian.AppendUint64(b, uint64(x)), nil
	case uint64:
		return binary.LittleEndian.AppendUint64(b, x), nil
	case float64:
		if !math.IsNaN(x) && !math.IsInf(x, 0) && math.Trunc(x) == x && x >= math.MinInt64 && x <= math.MaxInt64 {
			return binary.LittleEndian.AppendUint64(b, uint64(int64(x))), nil
		}
		return binary.LittleEndian.AppendUint64(b, math.Float64bits(x)), nil
	case bool:
		if x {
			return append(b, 1), nil
		}
		return append(b, 0), nil
	case string:
		return appendBsatnString(b, x), nil
	case []byte:
		return appendBsatnBytes(b, x), nil
	case map[string]any:
		typ, _ := x["type"].(string)
		val := x["value"]
		switch typ {
		case "i64":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return binary.LittleEndian.AppendUint64(b, uint64(n)), nil
		case "u64":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return binary.LittleEndian.AppendUint64(b, uint64(n)), nil
		case "i32":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return binary.LittleEndian.AppendUint32(b, uint32(int32(n))), nil
		case "u32":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return binary.LittleEndian.AppendUint32(b, uint32(n)), nil
		case "i16":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return binary.LittleEndian.AppendUint16(b, uint16(int16(n))), nil
		case "u16":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return binary.LittleEndian.AppendUint16(b, uint16(n)), nil
		case "i8":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return append(b, byte(int8(n))), nil
		case "u8":
			n, err := asInt64(val)
			if err != nil {
				return nil, err
			}
			return append(b, byte(n)), nil
		case "f64":
			if f, ok := val.(float64); ok {
				return binary.LittleEndian.AppendUint64(b, math.Float64bits(f)), nil
			}
			return nil, fmt.Errorf("expected float64 for f64")
		case "str":
			s, ok := val.(string)
			if !ok {
				return nil, fmt.Errorf("expected string for str")
			}
			return appendBsatnString(b, s), nil
		case "bool":
			bv, ok := val.(bool)
			if !ok {
				return nil, fmt.Errorf("expected bool for bool")
			}
			if bv {
				return append(b, 1), nil
			}
			return append(b, 0), nil
		default:
			return nil, fmt.Errorf("unsupported typed arg %q", typ)
		}
	default:
		return nil, fmt.Errorf("unsupported BSATN arg type %T", v)
	}
}

func encodeArgsBSATN(args []any) ([]byte, error) {
	buf := make([]byte, 0, len(args)*16)
	for _, a := range args {
		var err error
		buf, err = encodeBsatnValue(buf, a)
		if err != nil {
			return nil, err
		}
	}
	return buf, nil
}

func countQueryRows(buf []byte, off int) (uint32, int, error) {
	if off+4 > len(buf) {
		return 0, 0, fmt.Errorf("truncated QueryRows table count")
	}
	tableCount := int(binary.LittleEndian.Uint32(buf[off : off+4]))
	off += 4
	var totalRows uint32
	for i := 0; i < tableCount; i++ {
		_, nextOff, err := readBsatnString(buf, off) // RawIdentifier table
		if err != nil {
			return 0, 0, fmt.Errorf("table[%d] name: %w", i, err)
		}
		off = nextOff
		if off >= len(buf) {
			return 0, 0, fmt.Errorf("table[%d] missing RowSizeHint tag", i)
		}
		hintTag := buf[off]
		off++
		var rowCount uint32
		switch hintTag {
		case rowSizeHintFixedSize:
			if off+2 > len(buf) {
				return 0, 0, fmt.Errorf("table[%d] truncated FixedSize", i)
			}
			rowSize := binary.LittleEndian.Uint16(buf[off : off+2])
			off += 2
			rowsData, afterData, err := readBsatnBytes(buf, off)
			if err != nil {
				return 0, 0, fmt.Errorf("table[%d] rows_data: %w", i, err)
			}
			off = afterData
			if rowSize > 0 && len(rowsData) > 0 {
				rowCount = uint32(len(rowsData) / int(rowSize))
			}
		case rowSizeHintRowOffsets:
			if off+4 > len(buf) {
				return 0, 0, fmt.Errorf("table[%d] truncated RowOffsets len", i)
			}
			nOffsets := int(binary.LittleEndian.Uint32(buf[off : off+4]))
			off += 4
			if nOffsets < 0 || off+nOffsets*8 > len(buf) {
				return 0, 0, fmt.Errorf("table[%d] truncated RowOffsets data", i)
			}
			off += nOffsets * 8
			_, afterData, err := readBsatnBytes(buf, off)
			if err != nil {
				return 0, 0, fmt.Errorf("table[%d] rows_data: %w", i, err)
			}
			off = afterData
			rowCount = uint32(nOffsets)
		default:
			return 0, 0, fmt.Errorf("table[%d] unknown RowSizeHint tag 0x%02x", i, hintTag)
		}
		totalRows += rowCount
	}
	return totalRows, off, nil
}

func decodeBsatnStringPayload(raw []byte) string {
	if len(raw) >= 4 {
		n := int(binary.LittleEndian.Uint32(raw[0:4]))
		if n >= 0 && 4+n == len(raw) {
			return string(raw[4:])
		}
	}
	return string(raw)
}

func decodeProcedureReturned(raw []byte) (bool, string) {
	// Check Result<String, String>: tag(1) + u32le(len) + utf8
	if len(raw) >= 5 && (raw[0] == 0x00 || raw[0] == 0x01) {
		n := int(binary.LittleEndian.Uint32(raw[1:5]))
		if n >= 0 && 5+n == len(raw) {
			s := string(raw[5:])
			return raw[0] == 0x00, s
		}
	}
	// Check plain String: u32le(len) + utf8
	if len(raw) >= 4 {
		n := int(binary.LittleEndian.Uint32(raw[0:4]))
		if n >= 0 && 4+n == len(raw) {
			return true, string(raw[4:])
		}
	}
	return true, string(raw)
}

func (c *Client) sendAndRecvLocked(reqFrame []byte, expectTag byte, matchReqID uint32) ([]byte, error) {
	if c.conn == nil {
		if err := c.dial(); err != nil {
			return nil, err
		}
	}
	_ = c.conn.SetWriteDeadline(time.Now().Add(30 * time.Second))
	if err := c.conn.WriteMessage(websocket.BinaryMessage, reqFrame); err != nil {
		_ = c.dial()
		return nil, err
	}

	_ = c.conn.SetReadDeadline(time.Now().Add(30 * time.Second))
	for {
		msgType, raw, err := c.conn.ReadMessage()
		if err != nil {
			_ = c.dial()
			return nil, err
		}
		if msgType != websocket.BinaryMessage {
			continue
		}
		payload, err := unwrapServerFrame(raw)
		if err != nil {
			return nil, err
		}
		if len(payload) < 1 {
			continue
		}
		tag := payload[0]
		if tag == serverMsgTransactionUpdate {
			continue
		}
		if tag != expectTag {
			return nil, fmt.Errorf("expected server message tag 0x%02x, got 0x%02x", expectTag, tag)
		}
		_ = matchReqID
		return payload, nil
	}
}

func (c *Client) OneOffQuery(sql string) QueryResult {
	start := time.Now()
	reqID := c.nextReqID.Add(1)

	frame := make([]byte, 0, 1+4+4+len(sql))
	frame = append(frame, clientMsgOneOffQuery)
	frame = binary.LittleEndian.AppendUint32(frame, reqID)
	frame = appendBsatnString(frame, sql)

	c.mu.Lock()
	payload, err := c.sendAndRecvLocked(frame, serverMsgOneOffQueryResult, reqID)
	c.mu.Unlock()
	durMs := time.Since(start).Seconds() * 1000.0
	if err != nil {
		return QueryResult{Ok: false, DurationMs: durMs, Error: err.Error()}
	}

	if len(payload) < 6 {
		return QueryResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("short OneOffQueryResult (%d bytes)", len(payload))}
	}
	respReqID := binary.LittleEndian.Uint32(payload[1:5])
	if respReqID != reqID {
		return QueryResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("request_id mismatch: got %d want %d", respReqID, reqID)}
	}
	resTag := payload[5]
	if resTag == 0x01 {
		errMsg, _, err := readBsatnString(payload, 6)
		if err != nil {
			return QueryResult{Ok: false, DurationMs: durMs, Error: err.Error()}
		}
		return QueryResult{Ok: false, DurationMs: durMs, Error: errMsg}
	}
	if resTag != 0x00 {
		return QueryResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("unknown OneOffQueryResult Result tag 0x%02x", resTag)}
	}
	rows, _, err := countQueryRows(payload, 6)
	if err != nil {
		return QueryResult{Ok: false, DurationMs: durMs, Error: err.Error()}
	}
	return QueryResult{Ok: true, DurationMs: durMs, RowCount: rows}
}

func (c *Client) CallReducer(reducer string, args []any) CallResult {
	start := time.Now()
	encodedArgs, err := encodeArgsBSATN(args)
	if err != nil {
		return CallResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
	}
	reqID := c.nextReqID.Add(1)

	frame := make([]byte, 0, 1+4+1+4+len(reducer)+4+len(encodedArgs))
	frame = append(frame, clientMsgCallReducer)
	frame = binary.LittleEndian.AppendUint32(frame, reqID)
	frame = append(frame, 0x00) // CallReducerFlags::Default
	frame = appendBsatnString(frame, reducer)
	frame = appendBsatnBytes(frame, encodedArgs)

	c.mu.Lock()
	payload, err := c.sendAndRecvLocked(frame, serverMsgReducerResult, reqID)
	c.mu.Unlock()
	durMs := time.Since(start).Seconds() * 1000.0
	if err != nil {
		return CallResult{Ok: false, DurationMs: durMs, Error: err.Error()}
	}

	// [tag=0x06][request_id:u32][timestamp:i64][ReducerOutcome:u8...]
	if len(payload) < 1+4+8+1 {
		return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("short ReducerResult (%d bytes)", len(payload))}
	}
	respReqID := binary.LittleEndian.Uint32(payload[1:5])
	if respReqID != reqID {
		return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("request_id mismatch: got %d want %d", respReqID, reqID)}
	}
	outcomeTag := payload[13]
	switch outcomeTag {
	case reducerOutcomeOkEmpty:
		return CallResult{Ok: true, DurationMs: durMs}
	case reducerOutcomeOk:
		retVal, _, err := readBsatnBytes(payload, 14)
		if err != nil {
			return CallResult{Ok: false, DurationMs: durMs, Error: err.Error()}
		}
		return CallResult{Ok: true, DurationMs: durMs, Result: decodeBsatnStringPayload(retVal)}
	case reducerOutcomeErr:
		errBytes, _, err := readBsatnBytes(payload, 14)
		if err != nil {
			return CallResult{Ok: false, DurationMs: durMs, Error: err.Error()}
		}
		return CallResult{Ok: false, DurationMs: durMs, Error: decodeBsatnStringPayload(errBytes)}
	case reducerOutcomeInternalError:
		errMsg, _, err := readBsatnString(payload, 14)
		if err != nil {
			return CallResult{Ok: false, DurationMs: durMs, Error: err.Error()}
		}
		return CallResult{Ok: false, DurationMs: durMs, Error: errMsg}
	default:
		return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("unknown ReducerOutcome tag 0x%02x", outcomeTag)}
	}
}

func (c *Client) CallProcedure(procedure string, args []any) CallResult {
	start := time.Now()
	encodedArgs, err := encodeArgsBSATN(args)
	if err != nil {
		return CallResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
	}
	reqID := c.nextReqID.Add(1)

	frame := make([]byte, 0, 1+4+1+4+len(procedure)+4+len(encodedArgs))
	frame = append(frame, clientMsgCallProcedure)
	frame = binary.LittleEndian.AppendUint32(frame, reqID)
	frame = append(frame, 0x00) // CallProcedureFlags::Default
	frame = appendBsatnString(frame, procedure)
	frame = appendBsatnBytes(frame, encodedArgs)

	c.mu.Lock()
	payload, err := c.sendAndRecvLocked(frame, serverMsgProcedureResult, reqID)
	c.mu.Unlock()
	durMs := time.Since(start).Seconds() * 1000.0
	if err != nil {
		return CallResult{Ok: false, DurationMs: durMs, Error: err.Error()}
	}

	// ProcedureResult field order in v2.rs:
	// [tag=0x07][status:ProcedureStatus][timestamp:i64][duration:i64][request_id:u32]
	if len(payload) < 1+1+4+8+8+4 {
		return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("short ProcedureResult (%d bytes)", len(payload))}
	}
	statusTag := payload[1]
	off := 2
	var rawRet []byte
	var internalErr string
	switch statusTag {
	case procedureStatusReturned:
		rawRet, off, err = readBsatnBytes(payload, off)
		if err != nil {
			return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("ProcedureResult Returned bytes: %v", err)}
		}
	case procedureStatusInternalError:
		internalErr, off, err = readBsatnString(payload, off)
		if err != nil {
			return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("ProcedureResult InternalError: %v", err)}
		}
	default:
		return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("unknown ProcedureStatus tag 0x%02x", statusTag)}
	}
	if off+8+8+4 > len(payload) {
		return CallResult{Ok: false, DurationMs: durMs, Error: fmt.Sprintf("truncated ProcedureResult tail at %d (len=%d)", off, len(payload))}
	}
	// skip timestamp (8 bytes)
	off += 8
	execUs := int64(binary.LittleEndian.Uint64(payload[off : off+8]))
	off += 8
	respReqID := binary.LittleEndian.Uint32(payload[off : off+4])
	if respReqID != reqID {
		return CallResult{Ok: false, ExecUs: execUs, DurationMs: durMs, Error: fmt.Sprintf("request_id mismatch: got %d want %d", respReqID, reqID)}
	}
	if statusTag == procedureStatusInternalError {
		return CallResult{Ok: false, ExecUs: execUs, DurationMs: durMs, Error: internalErr}
	}
	ok, resStr := decodeProcedureReturned(rawRet)
	if !ok {
		return CallResult{Ok: false, ExecUs: execUs, DurationMs: durMs, Error: resStr}
	}
	return CallResult{Ok: true, ExecUs: execUs, DurationMs: durMs, Result: resStr}
}
