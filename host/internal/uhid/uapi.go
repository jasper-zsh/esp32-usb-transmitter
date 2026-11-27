package uhid

import (
	"encoding/binary"
	"fmt"
)

// Linux UAPI include/uapi/linux/uhid.h constants & packed event builders.
const (
	UhidDestroy        uint32 = 1
	UhidStart          uint32 = 2
	UhidStop           uint32 = 3
	UhidOpen           uint32 = 4
	UhidClose          uint32 = 5
	UhidOutput         uint32 = 6
	UhidGetReport      uint32 = 9
	UhidGetReportReply uint32 = 10
	UhidCreate2        uint32 = 11
	UhidInput2         uint32 = 12
	UhidSetReport      uint32 = 13
	UhidSetReportReply uint32 = 14

	BusUSB        uint16 = 0x0003
	UhidDataMax   int    = 4096
	UhidEventSize int    = 4380 // sizeof(struct uhid_event)
)

// PackCreate2 packs struct uhid_event for UHID_CREATE2 (exact size: 4376 bytes).
func PackCreate2(name, phys, uniq string, vid, pid, version uint32, rdesc []byte, bus uint16, country uint32) ([]byte, error) {
	if len(rdesc) > UhidDataMax {
		return nil, fmt.Errorf("rdesc exceeds %d bytes", UhidDataMax)
	}
	buf := make([]byte, 4+128+64+64+2+2+4+4+4+4+UhidDataMax) // 4376
	binary.LittleEndian.PutUint32(buf[0:4], UhidCreate2)
	copyCString(buf[4:132], name)
	copyCString(buf[132:196], phys)
	copyCString(buf[196:260], uniq)
	binary.LittleEndian.PutUint16(buf[260:262], uint16(len(rdesc)))
	binary.LittleEndian.PutUint16(buf[262:264], bus)
	binary.LittleEndian.PutUint32(buf[264:268], vid)
	binary.LittleEndian.PutUint32(buf[268:272], pid)
	binary.LittleEndian.PutUint32(buf[272:276], version)
	binary.LittleEndian.PutUint32(buf[276:280], country)
	copy(buf[280:280+len(rdesc)], rdesc)
	return buf, nil
}

// PackInput2 packs UHID_INPUT2 (exact size: 4102 bytes).
func PackInput2(report []byte) ([]byte, error) {
	if len(report) > UhidDataMax {
		return nil, fmt.Errorf("input report exceeds %d bytes", UhidDataMax)
	}
	buf := make([]byte, 4+2+UhidDataMax) // 4102
	binary.LittleEndian.PutUint32(buf[0:4], UhidInput2)
	binary.LittleEndian.PutUint16(buf[4:6], uint16(len(report)))
	copy(buf[6:6+len(report)], report)
	return buf, nil
}

// PackDestroy packs UHID_DESTROY (exact size: 4 bytes).
func PackDestroy() []byte {
	buf := make([]byte, 4)
	binary.LittleEndian.PutUint32(buf[0:4], UhidDestroy)
	return buf
}

// PackGetReportReply packs UHID_GET_REPORT_REPLY (exact size: 4108 bytes).
func PackGetReportReply(reqID uint32, errCode uint16, data []byte) ([]byte, error) {
	if len(data) > UhidDataMax {
		return nil, fmt.Errorf("get_report reply exceeds %d bytes", UhidDataMax)
	}
	buf := make([]byte, 4+4+2+2+UhidDataMax) // 4108
	binary.LittleEndian.PutUint32(buf[0:4], UhidGetReportReply)
	binary.LittleEndian.PutUint32(buf[4:8], reqID)
	binary.LittleEndian.PutUint16(buf[8:10], errCode)
	binary.LittleEndian.PutUint16(buf[10:12], uint16(len(data)))
	copy(buf[12:12+len(data)], data)
	return buf, nil
}

// PackSetReportReply packs UHID_SET_REPORT_REPLY (exact size: 10 bytes).
func PackSetReportReply(reqID uint32, errCode uint16) []byte {
	buf := make([]byte, 10)
	binary.LittleEndian.PutUint32(buf[0:4], UhidSetReportReply)
	binary.LittleEndian.PutUint32(buf[4:8], reqID)
	binary.LittleEndian.PutUint16(buf[8:10], errCode)
	return buf
}

func copyCString(dst []byte, s string) {
	if len(dst) == 0 {
		return
	}
	maxLen := len(dst) - 1
	if len(s) > maxLen {
		s = s[:maxLen]
	}
	copy(dst, s)
}
