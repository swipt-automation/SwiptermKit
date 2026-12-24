package macimport

import (
	"encoding/binary"
	"slices"
	"strconv"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
)

const (
	recordTypeSchemaInfo          uint32 = 0x00000000
	recordTypeSchemaIndexes       uint32 = 0x00000001
	recordTypeSchemaAttributes    uint32 = 0x00000002
	recordTypeSchemaParsingModule uint32 = 0x00000003
	recordTypeCertificate         uint32 = 0x0000000b
	recordTypePublicKey           uint32 = 0x0000000f
	recordTypePrivateKey          uint32 = 0x00000010
	recordTypeSymmetricKey        uint32 = 0x00000011
	recordTypeX509Certificate     uint32 = 0x80001000
	recordTypeMetadata            uint32 = 0x80008000
	keychainHeaderLength                 = 20
	tableHeaderLength                    = 28
	recordHeaderLength                   = 24
	attributeOffsetFlag                  = 1
)

type attributeFormat uint32

const (
	attributeFormatString   attributeFormat = 0
	attributeFormatSint32   attributeFormat = 1
	attributeFormatUint32   attributeFormat = 2
	attributeFormatBigNum   attributeFormat = 3
	attributeFormatReal     attributeFormat = 4
	attributeFormatTimeDate attributeFormat = 5
	attributeFormatBlob     attributeFormat = 6
)

type attributeDefinition struct {
	id     uint32
	name   string
	format attributeFormat
}

type keychainValue struct {
	format attributeFormat
	bytes  []byte
}

func (v keychainValue) asUint32() (uint32, bool) {
	if v.format != attributeFormatUint32 && v.format != attributeFormatSint32 || len(v.bytes) != 4 {
		return 0, false
	}
	return binary.BigEndian.Uint32(v.bytes), true
}

type keychainRecord struct {
	number  uint32
	keyData []byte
	values  []*keychainValue
	attrs   []attributeDefinition
}

func (r *keychainRecord) attribute(name string) (keychainValue, bool) {
	for index, attr := range r.attrs {
		if strings.EqualFold(attr.name, name) && index < len(r.values) && r.values[index] != nil {
			return *r.values[index], true
		}
	}
	return keychainValue{}, false
}

type keychainTable struct {
	recordType uint32
	attributes []attributeDefinition
	records    []keychainRecord
}

type keychainDatabase struct {
	tables map[uint32]*keychainTable
}

func parseKeychain(data []byte) (*keychainDatabase, error) {
	if len(data) < keychainHeaderLength || string(data[:4]) != "kych" {
		return nil, E.New("not a keychain database")
	}
	version := binary.BigEndian.Uint32(data[4:8])
	if version != 0x00010000 {
		return nil, E.New("unsupported keychain version ", version)
	}
	tablesOffset := int(binary.BigEndian.Uint32(data[12:16]))
	if tablesOffset < keychainHeaderLength || tablesOffset+8 > len(data) {
		return nil, E.New("invalid keychain table offset")
	}
	tableCount := int(binary.BigEndian.Uint32(data[tablesOffset+4 : tablesOffset+8]))
	if tableCount < 0 || tableCount > 4096 || tablesOffset+8+4*tableCount > len(data) {
		return nil, E.New("invalid keychain table count")
	}
	tableOffsets := make([]int, tableCount)
	for index := range tableCount {
		offset := binary.BigEndian.Uint32(data[tablesOffset+8+4*index : tablesOffset+12+4*index])
		tableOffsets[index] = tablesOffset + int(offset)
	}

	bootstrap := map[uint32][]attributeDefinition{
		recordTypeSchemaInfo: {
			{id: 0, name: "RelationID", format: attributeFormatUint32},
			{id: 1, name: "RelationName", format: attributeFormatString},
		},
		recordTypeSchemaIndexes: {
			{id: 0, name: "RelationID", format: attributeFormatUint32},
			{id: 1, name: "IndexID", format: attributeFormatUint32},
			{id: 2, name: "AttributeID", format: attributeFormatUint32},
			{id: 3, name: "IndexType", format: attributeFormatUint32},
			{id: 4, name: "IndexedDataLocation", format: attributeFormatUint32},
		},
		recordTypeSchemaAttributes: {
			{id: 0, name: "RelationID", format: attributeFormatUint32},
			{id: 1, name: "AttributeID", format: attributeFormatUint32},
			{id: 2, name: "AttributeNameFormat", format: attributeFormatUint32},
			{id: 3, name: "AttributeName", format: attributeFormatString},
			{id: 4, name: "AttributeNameID", format: attributeFormatBlob},
			{id: 5, name: "AttributeFormat", format: attributeFormatUint32},
		},
		recordTypeSchemaParsingModule: {
			{id: 0, name: "RelationID", format: attributeFormatUint32},
			{id: 1, name: "AttributeID", format: attributeFormatUint32},
			{id: 2, name: "ModuleID", format: attributeFormatBlob},
			{id: 3, name: "AddinVersion", format: attributeFormatString},
			{id: 4, name: "SSID", format: attributeFormatUint32},
			{id: 5, name: "SubserviceType", format: attributeFormatUint32},
		},
	}
	schemaTables := make(map[uint32]*keychainTable)
	for _, tableOffset := range tableOffsets {
		if tableOffset+tableHeaderLength > len(data) {
			return nil, E.New("truncated keychain table")
		}
		recordType := binary.BigEndian.Uint32(data[tableOffset+4 : tableOffset+8])
		attributes, ok := bootstrap[recordType]
		if !ok {
			continue
		}
		table, err := parseTable(data, tableOffset, recordType, attributes)
		if err != nil {
			return nil, err
		}
		schemaTables[recordType] = table
	}
	attributesTable := schemaTables[recordTypeSchemaAttributes]
	if attributesTable == nil {
		return nil, E.New("missing keychain schema attributes table")
	}
	relationAttributes := make(map[uint32][]attributeDefinition)
	for index := range attributesTable.records {
		record := &attributesTable.records[index]
		relationID, ok := recordAttributeUint32(record, "RelationID")
		if !ok {
			continue
		}
		attributeID, ok := recordAttributeUint32(record, "AttributeID")
		if !ok {
			continue
		}
		formatValue, _ := recordAttributeUint32(record, "AttributeFormat")
		name := recordAttributeName(record, attributeID)
		relationAttributes[relationID] = append(relationAttributes[relationID], attributeDefinition{
			id:     attributeID,
			name:   name,
			format: attributeFormat(formatValue),
		})
	}
	database := &keychainDatabase{tables: make(map[uint32]*keychainTable)}
	for _, tableOffset := range tableOffsets {
		if tableOffset+tableHeaderLength > len(data) {
			return nil, E.New("truncated keychain table")
		}
		recordType := binary.BigEndian.Uint32(data[tableOffset+4 : tableOffset+8])
		attributes, ok := bootstrap[recordType]
		if !ok {
			attributes = relationAttributes[recordType]
		}
		if schemaTable := schemaTables[recordType]; schemaTable != nil {
			database.tables[recordType] = schemaTable
			continue
		}
		table, err := parseTable(data, tableOffset, recordType, attributes)
		if err != nil {
			return nil, err
		}
		database.tables[recordType] = table
	}
	return database, nil
}

func parseTable(data []byte, tableOffset int, recordType uint32, attributes []attributeDefinition) (*keychainTable, error) {
	if tableOffset+tableHeaderLength > len(data) {
		return nil, E.New("truncated keychain table")
	}
	slotCount := int(binary.BigEndian.Uint32(data[tableOffset+24 : tableOffset+28]))
	if slotCount < 0 || slotCount > 1<<20 || tableOffset+tableHeaderLength+4*slotCount > len(data) {
		return nil, E.New("invalid keychain table slot count")
	}
	table := &keychainTable{recordType: recordType, attributes: attributes}
	for index := range slotCount {
		slotOffset := binary.BigEndian.Uint32(data[tableOffset+tableHeaderLength+4*index : tableOffset+tableHeaderLength+4*index+4])
		if slotOffset == 0 || slotOffset&1 != 0 {
			continue
		}
		recordOffset := tableOffset + int(slotOffset)
		record, err := parseRecord(data, recordOffset, attributes)
		if err != nil {
			return nil, err
		}
		table.records = append(table.records, record)
	}
	return table, nil
}

func parseRecord(data []byte, recordOffset int, attributes []attributeDefinition) (keychainRecord, error) {
	if recordOffset < 0 || recordOffset+recordHeaderLength > len(data) {
		return keychainRecord{}, E.New("truncated keychain record")
	}
	recordSize := int(binary.BigEndian.Uint32(data[recordOffset : recordOffset+4]))
	recordNumber := binary.BigEndian.Uint32(data[recordOffset+4 : recordOffset+8])
	keyDataSize := int(binary.BigEndian.Uint32(data[recordOffset+16 : recordOffset+20]))
	offsetsStart := recordOffset + recordHeaderLength
	keyDataStart := offsetsStart + 4*len(attributes)
	if recordSize < recordHeaderLength+4*len(attributes) || recordOffset+recordSize > len(data) ||
		keyDataStart < recordOffset || keyDataStart+keyDataSize > recordOffset+recordSize {
		return keychainRecord{}, E.New("invalid keychain record layout")
	}
	record := keychainRecord{
		number:  recordNumber,
		keyData: data[keyDataStart : keyDataStart+keyDataSize],
		values:  make([]*keychainValue, len(attributes)),
		attrs:   attributes,
	}
	recordEnd := recordOffset + recordSize
	for index, attr := range attributes {
		offset := binary.BigEndian.Uint32(data[offsetsStart+4*index : offsetsStart+4*index+4])
		if offset == 0 {
			continue
		}
		valueOffset := recordOffset + int(offset&^attributeOffsetFlag)
		if valueOffset < recordOffset || valueOffset >= recordEnd {
			return keychainRecord{}, E.New("keychain attribute offset out of range")
		}
		value, err := readValue(data, valueOffset, recordEnd, attr.format)
		if err != nil {
			return keychainRecord{}, err
		}
		record.values[index] = value
	}
	return record, nil
}

func readValue(data []byte, offset int, end int, format attributeFormat) (*keychainValue, error) {
	value := &keychainValue{format: format}
	switch format {
	case attributeFormatSint32, attributeFormatUint32:
		if offset+4 > end {
			return nil, E.New("truncated keychain integer attribute")
		}
		value.bytes = data[offset : offset+4]
	case attributeFormatTimeDate:
		if offset+16 > end {
			return nil, E.New("truncated keychain date attribute")
		}
		value.bytes = data[offset : offset+16]
	default:
		if offset+4 > end {
			return nil, E.New("truncated keychain attribute length")
		}
		length := int(binary.BigEndian.Uint32(data[offset : offset+4]))
		if length < 0 || offset+4+length > end {
			return nil, E.New("invalid keychain attribute length")
		}
		value.bytes = data[offset+4 : offset+4+length]
	}
	return value, nil
}

func recordAttributeUint32(record *keychainRecord, name string) (uint32, bool) {
	value, ok := record.attribute(name)
	if !ok {
		return 0, false
	}
	return value.asUint32()
}

func recordAttributeName(record *keychainRecord, attributeID uint32) string {
	if value, ok := record.attribute("AttributeName"); ok && len(value.bytes) > 0 {
		if name := strings.TrimRight(string(value.bytes), "\x00"); name != "" {
			return name
		}
	}
	if value, ok := record.attribute("AttributeNameID"); ok && len(value.bytes) > 0 {
		if name := strings.TrimRight(string(value.bytes), "\x00"); name != "" {
			return name
		}
	}
	var encoded [4]byte
	binary.BigEndian.PutUint32(encoded[:], attributeID)
	if slices.IndexFunc(encoded[:], func(b byte) bool { return b < 0x20 || b >= 0x7f }) < 0 {
		return string(encoded[:])
	}
	return "attr" + strconv.FormatUint(uint64(attributeID), 10)
}

func (db *keychainDatabase) table(recordType uint32) *keychainTable {
	return db.tables[recordType]
}

func (db *keychainDatabase) metadataRecord() (*keychainRecord, error) {
	table := db.tables[recordTypeMetadata]
	if table == nil || len(table.records) == 0 {
		return nil, E.New("missing keychain metadata record")
	}
	return &table.records[0], nil
}
