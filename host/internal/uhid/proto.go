// Package uhid implements the ESP32 WIFI_HID framed binary TCP protocol (port 5555)
// and Linux /dev/uhid kernel virtual HID bridge.
package uhid

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

const (
	ProtoMagic0     byte   = 'U'
	ProtoMagic1     byte   = 'H'
	ProtoVersion    byte   = 1
	ProtoHeaderSize int    = 8
	ProtoMaxPayload uint32 = 4096

	MsgDevAttach    byte = 0x01
	MsgDevDetach    byte = 0x02
	MsgInputReport  byte = 0x03
	MsgOutputReport byte = 0x04
	MsgGetReportReq byte = 0x05
	MsgGetReportRsp byte = 0x06
	MsgPing         byte = 0x07
	MsgPong         byte = 0x08

	RTypeFeature byte = 0
	RTypeOutput  byte = 1
	RTypeInput   byte = 2

	DefaultTCPPort = 5555
)

// DevAttachInfo represents a decoded MSG_DEV_ATTACH payload.
type DevAttachInfo struct {
	Iface uint8
	VID   uint16
	PID   uint16
	BCD   uint16
	Name  string
	RDesc []byte
}

// PackWireFrame encodes a framed binary protocol packet matching main/uhid_proto.h.
func PackWireFrame(msgType byte, payload []byte) ([]byte, error) {
	if uint32(len(payload)) > ProtoMaxPayload {
		return nil, fmt.Errorf("payload too large: %d", len(payload))
	}
	frame := make([]byte, ProtoHeaderSize+len(payload))
	frame[0] = ProtoMagic0
	frame[1] = ProtoMagic1
	frame[2] = ProtoVersion
	frame[3] = msgType
	binary.LittleEndian.PutUint32(frame[4:8], uint32(len(payload)))
	copy(frame[8:], payload)
	return frame, nil
}

// UnpackWireHeader decodes an 8-byte wire frame header.
func UnpackWireHeader(hdr []byte) (byte, uint32, error) {
	if len(hdr) != ProtoHeaderSize {
		return 0, 0, errors.New("short wire header")
	}
	if hdr[0] != ProtoMagic0 || hdr[1] != ProtoMagic1 || hdr[2] != ProtoVersion {
		return 0, 0, fmt.Errorf("bad wire header magic=%x%x ver=%d", hdr[0], hdr[1], hdr[2])
	}
	plen := binary.LittleEndian.Uint32(hdr[4:8])
	if plen > ProtoMaxPayload {
		return 0, 0, fmt.Errorf("payload too large: %d", plen)
	}
	return hdr[3], plen, nil
}

// ReadFrame reads one complete wire frame from r.
func ReadFrame(r io.Reader) (byte, []byte, error) {
	var hdr [ProtoHeaderSize]byte
	if _, err := io.ReadFull(r, hdr[:]); err != nil {
		return 0, nil, err
	}
	msgType, plen, err := UnpackWireHeader(hdr[:])
	if err != nil {
		return 0, nil, err
	}
	if plen == 0 {
		return msgType, nil, nil
	}
	payload := make([]byte, plen)
	if _, err := io.ReadFull(r, payload); err != nil {
		return 0, nil, err
	}
	return msgType, payload, nil
}

// ParseDevAttachPayload decodes MSG_DEV_ATTACH payload:
// iface(1) vid(2) pid(2) bcd(2) nlen(1) name[nlen] rlen(2) rdesc[rlen]
func ParseDevAttachPayload(payload []byte) (DevAttachInfo, error) {
	if len(payload) < 10 {
		return DevAttachInfo{}, errors.New("attach payload too short")
	}
	iface := payload[0]
	vid := binary.LittleEndian.Uint16(payload[1:3])
	pid := binary.LittleEndian.Uint16(payload[3:5])
	bcd := binary.LittleEndian.Uint16(payload[5:7])
	nlen := int(payload[7])
	off := 8
	if off+nlen+2 > len(payload) {
		return DevAttachInfo{}, errors.New("attach name truncated")
	}
	name := string(payload[off : off+nlen])
	off += nlen
	rlen := int(binary.LittleEndian.Uint16(payload[off : off+2]))
	off += 2
	if off+rlen > len(payload) {
		return DevAttachInfo{}, errors.New("attach rdesc truncated")
	}
	rdesc := make([]byte, rlen)
	copy(rdesc, payload[off:off+rlen])
	return DevAttachInfo{
		Iface: iface,
		VID:   vid,
		PID:   pid,
		BCD:   bcd,
		Name:  name,
		RDesc: rdesc,
	}, nil
}
