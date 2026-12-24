package macimport

import (
	"encoding/binary"
	"slices"
)

const (
	aclEntryLead            uint32 = 0x00000000
	aclSubjectTag           uint32 = 0x0000007b
	aclSubjectLead          uint32 = 0x00000001
	aclSubjectAny           uint32 = 0x00000001
	aclSubjectTrustedApp    uint32 = 0x00000074
	aclTrustedAppLead       uint32 = 0x00000001
	aclSubjectTrailerFirst  uint32 = 0x01010000
	aclSubjectTrailerSecond uint32 = 0x01010000
	aclExportClearTag       uint32 = 115
)

type aclEntry struct {
	subjectAny    bool
	trustedPaths  []string
	authorization []uint32
}

type aclReader struct {
	data []byte
	at   int
}

func (r *aclReader) uint32() (uint32, bool) {
	if r.at < 0 || r.at+4 > len(r.data) {
		return 0, false
	}
	value := binary.BigEndian.Uint32(r.data[r.at : r.at+4])
	r.at += 4
	return value, true
}

func (r *aclReader) bytes(length int) ([]byte, bool) {
	if length < 0 || r.at < 0 || r.at+length > len(r.data) {
		return nil, false
	}
	value := r.data[r.at : r.at+length]
	r.at += length
	return value, true
}

func parseACLEntry(r *aclReader, owner bool) (aclEntry, bool) {
	lead, ok := r.uint32()
	if !ok || lead != aclEntryLead {
		return aclEntry{}, false
	}
	tag, ok := r.uint32()
	if !ok || tag != aclSubjectTag {
		return aclEntry{}, false
	}
	elementWord, ok := r.uint32()
	if !ok || elementWord == 0 {
		return aclEntry{}, false
	}
	subjectElements := int(elementWord - 1)
	if subjectElements > 64 {
		return aclEntry{}, false
	}
	subjectLead, ok := r.uint32()
	if !ok || subjectLead != aclSubjectLead {
		return aclEntry{}, false
	}
	entry := aclEntry{}
	if owner {
		if subjectElements != 0 {
			return aclEntry{}, false
		}
	} else if subjectElements > 0 {
		for range subjectElements {
			subjectType, ok := r.uint32()
			if !ok {
				return aclEntry{}, false
			}
			switch subjectType {
			case aclSubjectAny:
				if subjectElements != 1 {
					return aclEntry{}, false
				}
				entry.subjectAny = true
			case aclSubjectTrustedApp:
				lead, ok := r.uint32()
				if !ok || lead != aclTrustedAppLead {
					return aclEntry{}, false
				}
				hashLength, ok := r.uint32()
				if !ok || hashLength != 20 {
					return aclEntry{}, false
				}
				if _, ok := r.bytes(int(hashLength)); !ok {
					return aclEntry{}, false
				}
				commentLength, ok := r.uint32()
				if !ok || commentLength > 1<<16 {
					return aclEntry{}, false
				}
				comment, ok := r.bytes(int(commentLength))
				if !ok {
					return aclEntry{}, false
				}
				pathEnd := slices.Index(comment, 0)
				if pathEnd < 0 {
					entry.trustedPaths = append(entry.trustedPaths, string(comment))
				} else {
					entry.trustedPaths = append(entry.trustedPaths, string(comment[:pathEnd]))
				}
			default:
				return aclEntry{}, false
			}
		}
	}
	trailerFirst, ok := r.uint32()
	if !ok || trailerFirst != aclSubjectTrailerFirst {
		return aclEntry{}, false
	}
	trailerSecond, ok := r.uint32()
	if !ok || trailerSecond != aclSubjectTrailerSecond {
		return aclEntry{}, false
	}
	nameStart := r.at
	nameEnd := -1
	for index := r.at; index < len(r.data); index++ {
		if r.data[index] == 0 {
			nameEnd = index
			break
		}
	}
	if nameEnd < 0 {
		return aclEntry{}, false
	}
	nameLength := nameEnd - nameStart
	fieldLength := (nameLength + 1 + 3) &^ 3
	r.at = nameStart + fieldLength
	if r.at > len(r.data) {
		return aclEntry{}, false
	}
	if owner {
		return entry, true
	}
	if _, ok := r.uint32(); !ok {
		return aclEntry{}, false
	}
	if _, ok := r.uint32(); !ok {
		return aclEntry{}, false
	}
	tagCount, ok := r.uint32()
	if !ok || tagCount > 64 {
		return aclEntry{}, false
	}
	entry.authorization = make([]uint32, 0, tagCount)
	for range tagCount {
		tag, ok := r.uint32()
		if !ok {
			return aclEntry{}, false
		}
		entry.authorization = append(entry.authorization, tag)
	}
	return entry, true
}

func aclAllowsApplication(data []byte, path string) bool {
	if len(data) == 0 {
		return false
	}
	reader := &aclReader{data: data}
	if _, ok := parseACLEntry(reader, true); !ok {
		return false
	}
	count, ok := reader.uint32()
	if !ok || count > 64 {
		return false
	}
	for range count {
		entry, ok := parseACLEntry(reader, false)
		if !ok {
			return false
		}
		if !slices.Contains(entry.authorization, aclExportClearTag) {
			continue
		}
		if entry.subjectAny || slices.Contains(entry.trustedPaths, path) {
			return true
		}
	}
	return false
}
