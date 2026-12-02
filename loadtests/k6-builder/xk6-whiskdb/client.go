package whiskdb

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"io"
	"math"
	"net"
	"sync"
	"time"
)

const (
	opPing      byte = 0x01
	opSqlQuery  byte = 0x02
	opWhiskCall byte = 0x04
)

type SqlResult struct {
	Ok           bool    `js:"ok"`
	Status       uint16  `js:"status"`
	ExecUs       uint64  `js:"execUs"`
	DurationMs   float64 `js:"durationMs"`
	RowCount     uint32  `js:"rowCount"`
	RowsAffected uint64  `js:"rowsAffected"`
	Error        string  `js:"error"`
}

type CallResult struct {
	Ok         bool    `js:"ok"`
	Status     uint16  `js:"status"`
	ExecUs     uint64  `js:"execUs"`
	DurationMs float64 `js:"durationMs"`
	FuelUsed   uint64  `js:"fuelUsed"`
	Result     string  `js:"result"`
	Error      string  `js:"error"`
}

type Client struct {
	addr string
	mu   sync.Mutex
	conn net.Conn
	r    *bufio.Reader
	w    *bufio.Writer
}

func NewClient(addr string) (*Client, error) {
	c := &Client{addr: addr}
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
	conn, err := net.DialTimeout("tcp", c.addr, 5*time.Second)
	if err != nil {
		return err
	}
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
		_ = tc.SetKeepAlive(true)
	}
	c.conn = conn
	c.r = bufio.NewReaderSize(conn, 64*1024)
	c.w = bufio.NewWriterSize(conn, 64*1024)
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

func (c *Client) roundTrip(opcode byte, payload []byte) (uint16, uint64, []byte, error) {
	c.mu.Lock()
	defer c.mu.Unlock()

	if c.conn == nil {
		if err := c.dial(); err != nil {
			return 0, 0, nil, err
		}
	}

	frameLen := uint32(1 + len(payload))
	var hdr [5]byte
	binary.BigEndian.PutUint32(hdr[0:4], frameLen)
	hdr[4] = opcode

	_ = c.conn.SetDeadline(time.Now().Add(30 * time.Second))
	if _, err := c.w.Write(hdr[:]); err != nil {
		_ = c.dial()
		return 0, 0, nil, err
	}
	if len(payload) > 0 {
		if _, err := c.w.Write(payload); err != nil {
			_ = c.dial()
			return 0, 0, nil, err
		}
	}
	if err := c.w.Flush(); err != nil {
		_ = c.dial()
		return 0, 0, nil, err
	}

	var respLenBuf [4]byte
	if _, err := io.ReadFull(c.r, respLenBuf[:]); err != nil {
		_ = c.dial()
		return 0, 0, nil, err
	}
	respLen := binary.BigEndian.Uint32(respLenBuf[:])
	if respLen < 10 {
		_ = c.dial()
		return 0, 0, nil, fmt.Errorf("short response frame: %d bytes", respLen)
	}
	body := make([]byte, respLen)
	if _, err := io.ReadFull(c.r, body); err != nil {
		_ = c.dial()
		return 0, 0, nil, err
	}

	status := binary.BigEndian.Uint16(body[0:2])
	execUs := binary.BigEndian.Uint64(body[2:10])
	return status, execUs, body[10:], nil
}

func appendU32LE(b []byte, v uint32) []byte {
	return binary.LittleEndian.AppendUint32(b, v)
}

func appendU32BE(b []byte, v uint32) []byte {
	return binary.BigEndian.AppendUint32(b, v)
}

func appendStrBE(b []byte, s string) []byte {
	b = appendU32BE(b, uint32(len(s)))
	return append(b, s...)
}

func encodeSQLValue(b []byte, v any) ([]byte, error) {
	if v == nil {
		return append(b, 0), nil
	}
	switch x := v.(type) {
	case int:
		b = append(b, 1)
		return binary.LittleEndian.AppendUint64(b, uint64(int64(x))), nil
	case int64:
		b = append(b, 1)
		return binary.LittleEndian.AppendUint64(b, uint64(x)), nil
	case uint64:
		b = append(b, 1)
		return binary.LittleEndian.AppendUint64(b, x), nil
	case float64:
		if !math.IsNaN(x) && !math.IsInf(x, 0) && math.Trunc(x) == x && x >= math.MinInt64 && x <= math.MaxInt64 {
			b = append(b, 1)
			return binary.LittleEndian.AppendUint64(b, uint64(int64(x))), nil
		}
		b = append(b, 2)
		return binary.LittleEndian.AppendUint64(b, math.Float64bits(x)), nil
	case bool:
		b = append(b, 1)
		if x {
			return binary.LittleEndian.AppendUint64(b, 1), nil
		}
		return binary.LittleEndian.AppendUint64(b, 0), nil
	case string:
		b = append(b, 3)
		b = appendU32LE(b, uint32(len(x)))
		return append(b, x...), nil
	case []byte:
		b = append(b, 4)
		b = appendU32LE(b, uint32(len(x)))
		return append(b, x...), nil
	default:
		s := fmt.Sprint(x)
		b = append(b, 3)
		b = appendU32LE(b, uint32(len(s)))
		return append(b, s...), nil
	}
}

func skipSQLValue(buf []byte, off int) (int, error) {
	if off >= len(buf) {
		return 0, fmt.Errorf("truncated value tag")
	}
	tag := buf[off]
	off++
	switch tag {
	case 0:
		return off, nil
	case 1, 2:
		if off+8 > len(buf) {
			return 0, fmt.Errorf("truncated numeric value")
		}
		return off + 8, nil
	case 3, 4:
		if off+4 > len(buf) {
			return 0, fmt.Errorf("truncated string/blob len")
		}
		n := int(binary.LittleEndian.Uint32(buf[off : off+4]))
		off += 4
		if off+n > len(buf) {
			return 0, fmt.Errorf("truncated string/blob data")
		}
		return off + n, nil
	default:
		return 0, fmt.Errorf("unknown value tag: %d", tag)
	}
}

func (c *Client) Sql(query string, params []any) SqlResult {
	start := time.Now()
	buf := make([]byte, 0, 12+len(query)+len(params)*16)
	buf = appendU32LE(buf, uint32(len(query)))
	buf = append(buf, query...)
	buf = appendU32LE(buf, uint32(len(params)))
	var err error
	for _, p := range params {
		buf, err = encodeSQLValue(buf, p)
		if err != nil {
			return SqlResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
		}
	}

	status, execUs, resp, err := c.roundTrip(opSqlQuery, buf)
	durMs := time.Since(start).Seconds() * 1000.0
	if err != nil {
		return SqlResult{Ok: false, DurationMs: durMs, Error: err.Error()}
	}
	if status != 0 {
		return SqlResult{Ok: false, Status: status, ExecUs: execUs, DurationMs: durMs, Error: string(resp)}
	}

	off := 0
	if len(resp) < 4 {
		return SqlResult{Ok: false, Status: status, ExecUs: execUs, DurationMs: durMs, Error: "truncated col_count"}
	}
	colCount := int(binary.LittleEndian.Uint32(resp[off : off+4]))
	off += 4
	for i := 0; i < colCount; i++ {
		if off+4 > len(resp) {
			return SqlResult{Ok: false, DurationMs: durMs, Error: "truncated col name len"}
		}
		n := int(binary.LittleEndian.Uint32(resp[off : off+4]))
		off += 4 + n
		if off > len(resp) {
			return SqlResult{Ok: false, DurationMs: durMs, Error: "truncated col name"}
		}
	}
	if off+4 > len(resp) {
		return SqlResult{Ok: false, DurationMs: durMs, Error: "truncated row_count"}
	}
	rowCount := binary.LittleEndian.Uint32(resp[off : off+4])
	off += 4
	totalCells := int(rowCount) * colCount
	for i := 0; i < totalCells; i++ {
		off, err = skipSQLValue(resp, off)
		if err != nil {
			return SqlResult{Ok: false, DurationMs: durMs, Error: err.Error()}
		}
	}
	var rowsAffected uint64
	if off+8 <= len(resp) {
		rowsAffected = binary.LittleEndian.Uint64(resp[off : off+8])
	}

	return SqlResult{
		Ok:           true,
		Status:       status,
		ExecUs:       execUs,
		DurationMs:   durMs,
		RowCount:     rowCount,
		RowsAffected: rowsAffected,
	}
}

func (c *Client) Call(moduleName, funcName, argsJSON string) CallResult {
	start := time.Now()
	buf := make([]byte, 0, 12+len(moduleName)+len(funcName)+len(argsJSON))
	buf = appendStrBE(buf, moduleName)
	buf = appendStrBE(buf, funcName)
	buf = appendStrBE(buf, argsJSON)

	status, execUs, resp, err := c.roundTrip(opWhiskCall, buf)
	durMs := time.Since(start).Seconds() * 1000.0
	if err != nil {
		return CallResult{Ok: false, DurationMs: durMs, Error: err.Error()}
	}
	if status != 0 {
		return CallResult{Ok: false, Status: status, ExecUs: execUs, DurationMs: durMs, Error: string(resp)}
	}

	if len(resp) < 4 {
		return CallResult{Ok: false, Status: status, ExecUs: execUs, DurationMs: durMs, Error: "truncated result_json len"}
	}
	resLen := int(binary.BigEndian.Uint32(resp[0:4]))
	if 4+resLen > len(resp) {
		return CallResult{Ok: false, Status: status, ExecUs: execUs, DurationMs: durMs, Error: "truncated result_json"}
	}
	resultStr := string(resp[4 : 4+resLen])
	var fuelUsed uint64
	if 4+resLen+8 <= len(resp) {
		fuelUsed = binary.BigEndian.Uint64(resp[4+resLen : 4+resLen+8])
	}
	return CallResult{
		Ok:         true,
		Status:     status,
		ExecUs:     execUs,
		DurationMs: durMs,
		FuelUsed:   fuelUsed,
		Result:     resultStr,
	}
}
