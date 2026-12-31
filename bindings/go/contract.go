package vivarium

import (
	"bytes"
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"reflect"
	"strconv"
	"strings"
	"unicode"
)

// irSchema mirrors the normalized SchemaIr JSON envelope ("schemaVersion": "0.1").
type irSchema struct {
	// SchemaVersion is always "0.1".
	SchemaVersion string `json:"schemaVersion"`
	// PackageName is the snake_case Python guest package identifier.
	PackageName string `json:"packageName"`
	// EnvPrefix is the uppercase environment variable prefix.
	EnvPrefix string `json:"envPrefix"`
	// AppFolder is the session discovery directory name.
	AppFolder string `json:"appFolder"`
	// Enums lists declared integer-backed enums.
	Enums []irEnum `json:"enums,omitempty"`
	// Structs lists declared DTO structs.
	Structs []irStruct `json:"structs,omitempty"`
	// Unions lists declared tagged union types.
	Unions []irUnion `json:"unions,omitempty"`
	// Methods lists declared RPC commands and queries.
	Methods []irMethod `json:"methods,omitempty"`
	// Events lists declared broadcast events.
	Events []irEvent `json:"events,omitempty"`
}

// irEnum mirrors EnumIr.
type irEnum struct {
	// Name is the IR enum identifier.
	Name string `json:"name"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
	// Members lists ordered enum entries.
	Members []irEnumMember `json:"members"`
}

// irEnumMember mirrors EnumMemberIr.
type irEnumMember struct {
	// Name is the enum member identifier.
	Name string `json:"name"`
	// Value is the signed 32-bit wire discriminant.
	Value int32 `json:"value"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
}

// irStruct mirrors StructIr.
type irStruct struct {
	// Name is the IR struct identifier.
	Name string `json:"name"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
	// Fields lists ordered struct fields.
	Fields []irField `json:"fields"`
}

// irUnion mirrors UnionIr.
type irUnion struct {
	// Name is the IR union identifier.
	Name string `json:"name"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
	// Variants lists tagged union alternatives.
	Variants []irUnionVariant `json:"variants"`
}

// irUnionVariant mirrors UnionVariantIr.
type irUnionVariant struct {
	// Name is the wire "kind" discriminator tag.
	Name string `json:"name"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
	// Fields lists optional variant fields.
	Fields []irField `json:"fields,omitempty"`
}

// irField mirrors FieldIr.
type irField struct {
	// Name is the wire JSON field or parameter identifier.
	Name string `json:"name"`
	// Type is the normalized TypeRefIr object.
	Type map[string]any `json:"type"`
	// Default holds an optional DefaultValueIr object.
	Default map[string]any `json:"default,omitempty"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
}

// irMethod mirrors MethodIr.
type irMethod struct {
	// WireName is the full wire RPC method name.
	WireName string `json:"wireName"`
	// Namespace is the optional method namespace prefix.
	Namespace string `json:"namespace"`
	// Name is the local method name segment.
	Name string `json:"name"`
	// Kind is "command" or "query".
	Kind string `json:"kind"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
	// Params lists ordered RPC parameter definitions.
	Params []irField `json:"params,omitempty"`
	// ReturnType holds the optional TypeRefIr for non-void methods.
	ReturnType map[string]any `json:"returnType,omitempty"`
	// ErrorType holds the optional declared struct/union error IR name.
	ErrorType string `json:"errorType,omitempty"`
}

// irEvent mirrors EventIr.
type irEvent struct {
	// Topic is the full wire event topic name.
	Topic string `json:"topic"`
	// Namespace is the optional event namespace prefix.
	Namespace string `json:"namespace"`
	// Name is the local event name segment.
	Name string `json:"name"`
	// Summary is an optional documentation summary.
	Summary string `json:"summary,omitempty"`
	// PayloadType is the normalized payload TypeRefIr object.
	PayloadType map[string]any `json:"payloadType"`
}

// enumInfo tracks metadata for a registered Go int32-backed enum type.
type enumInfo struct {
	// name is the IR enum name.
	name string
	// typ is the Go reflect.Type of the enum.
	typ reflect.Type
	// byVal maps integer discriminants to member names.
	byVal map[int32]string
	// byName maps member names to integer discriminants.
	byName map[string]int32
}

// unionInfo tracks metadata for a registered Go interface-backed tagged union.
type unionInfo struct {
	// name is the IR union name.
	name string
	// ifaceType is the Go interface reflect.Type representing the union.
	ifaceType reflect.Type
	// variants maps wire "kind" tags to concrete variant struct reflect.Types.
	variants map[string]reflect.Type
	// variantFields maps wire "kind" tags to cached field metadata isolated from standalone structs.
	variantFields map[string]*structInfo
	// byType maps concrete variant struct reflect.Types back to wire "kind" tags.
	byType map[reflect.Type]string
}

// faultVariantInfo tracks unambiguous concrete variant metadata for Contract.Fault.
type faultVariantInfo struct {
	// tag is the wire "kind" discriminator when unambiguous.
	tag string
	// info holds cached field metadata for the variant struct.
	info *structInfo
	// ambiguous becomes true when the same Go struct backs multiple union variants.
	ambiguous bool
}

// structFieldMeta stores cached reflection and default metadata for a struct field.
type structFieldMeta struct {
	// index is the Go struct field index.
	index int
	// wireName is the JSON property name.
	wireName string
	// typ is the Go reflect.Type of the field.
	typ reflect.Type
	// hasDefault reports whether the field defines a vivarium:"default=..." tag.
	hasDefault bool
	// defaultVal holds the parsed default value matching typ.
	defaultVal any
	// defaultIR holds the serialized DefaultValueIr object.
	defaultIR map[string]any
}

// structInfo stores cached field metadata for a registered Go struct type.
type structInfo struct {
	// name is the IR struct name.
	name string
	// typ is the Go struct reflect.Type.
	typ reflect.Type
	// fields lists exported wire fields in declaration order.
	fields []structFieldMeta
}

// paramSpec records metadata for one RPC method parameter.
type paramSpec struct {
	// name is the wire JSON parameter name.
	name string
	// summary is an optional doc summary.
	summary string
	// hasDefault indicates whether defaultVal was supplied.
	hasDefault bool
	// defaultVal holds the Go default value.
	defaultVal any
}

// MethodOption configures parameters, summary, or typed throws errors on a Contract method.
type MethodOption func(*methodConfig)

// methodConfig collects MethodOption values while registering a command or query.
type methodConfig struct {
	// params lists declared parameter descriptors in signature order.
	params []paramSpec
	// summary stores an optional doc summary.
	summary string
	// throwsType holds the optional Go type declared via WithThrows.
	throwsType reflect.Type
}

// Arg declares a required wire RPC parameter name matching the next handler argument.
func Arg(name string) MethodOption {
	return func(mc *methodConfig) {
		mc.params = append(mc.params, paramSpec{name: name})
	}
}

// ArgDefault declares an optional wire RPC parameter with a typed default value.
func ArgDefault(name string, defaultValue any) MethodOption {
	return func(mc *methodConfig) {
		mc.params = append(mc.params, paramSpec{
			name:       name,
			hasDefault: true,
			defaultVal: defaultValue,
		})
	}
}

// WithSummary attaches a documentation summary emitted into the Python guest SDK.
func WithSummary(summary string) MethodOption {
	return func(mc *methodConfig) {
		mc.summary = summary
	}
}

// WithThrows declares a struct or registered union type returned as a typed domain error.
func WithThrows[E any]() MethodOption {
	return func(mc *methodConfig) {
		mc.throwsType = reflect.TypeOf((*E)(nil)).Elem()
	}
}

// EnumMember pairs an enum member name with its integer discriminant value.
type EnumMember[T ~int32] struct {
	// Name is the emitted enum member identifier.
	Name string
	// Value is the signed 32-bit discriminant value.
	Value T
}

// VariantSpec pairs a wire "kind" tag name with the concrete Go struct type for a union variant.
type VariantSpec struct {
	// tag is the wire discriminator emitted in "kind".
	tag string
	// typ is the concrete Go struct reflect.Type implementing the union interface.
	typ reflect.Type
}

// Variant declares a tagged union alternative backed by struct type V.
func Variant[V any](tag string) VariantSpec {
	t := reflect.TypeOf((*V)(nil)).Elem()
	if t.Kind() != reflect.Struct {
		panic(fmt.Sprintf("vivarium: union variant '%s' must be a struct, got %s", tag, t))
	}
	return VariantSpec{tag: tag, typ: t}
}

// methodEntry stores a compiled handler invocation wrapper and its metadata.
type methodEntry struct {
	// wireName is the full wire method name.
	wireName string
	// isQuery reports whether the method is a read-only query.
	isQuery bool
	// fn is the reflected Go handler function value.
	fn reflect.Value
	// hasCtx indicates whether parameter 0 is *RequestContext.
	hasCtx bool
	// argTypes lists the Go reflect.Types of the wire arguments.
	argTypes []reflect.Type
	// params lists parameter metadata aligned with argTypes.
	params []paramSpec
	// throwsType holds the optional declared domain error type.
	throwsType reflect.Type
}

// Contract builds normalized SchemaIr JSON, dispatches JSON-RPC requests without CLI codegen,
// and exports the zero-dependency Python guest SDK via vivarium_ffi.
type Contract struct {
	// packageName is the snake_case Python guest package name.
	packageName string
	// envPrefix is the uppercase environment variable prefix.
	envPrefix string
	// appFolder is the session discovery directory name.
	appFolder string
	// schema accumulates normalized enums, structs, unions, methods, and events.
	schema irSchema
	// enums maps registered Go enum reflect.Types to metadata.
	enums map[reflect.Type]*enumInfo
	// unions maps registered Go union interface reflect.Types to metadata.
	unions map[reflect.Type]*unionInfo
	// structs maps registered standalone Go struct reflect.Types to cached field metadata.
	structs map[reflect.Type]*structInfo
	// faultVariants maps concrete union variant struct types to tag metadata for Contract.Fault.
	faultVariants map[reflect.Type]*faultVariantInfo
	// claimed maps IR type names to Go reflect.Types to detect collisions.
	claimed map[string]reflect.Type
	// methods maps wire method names to compiled dispatch entries.
	methods map[string]*methodEntry
	// queries tracks wire method names registered as read-only queries.
	queries map[string]bool
	// events maps wire event topics to their payload reflect.Type.
	events map[string]reflect.Type
	// err accumulates the first registration error encountered so fluent chains stay concise.
	err error
}

// NewContract creates a new Go-native Vivarium RPC contract for packageName.
func NewContract(packageName string) *Contract {
	return &Contract{
		packageName: packageName,
		envPrefix:   strings.ToUpper(packageName),
		appFolder:   toPascalCaseGo(packageName),
		schema: irSchema{
			SchemaVersion: "0.1",
			PackageName:   packageName,
		},
		enums:         make(map[reflect.Type]*enumInfo),
		unions:        make(map[reflect.Type]*unionInfo),
		structs:       make(map[reflect.Type]*structInfo),
		faultVariants: make(map[reflect.Type]*faultVariantInfo),
		claimed:       make(map[string]reflect.Type),
		methods: make(map[string]*methodEntry),
		queries: make(map[string]bool),
		events:  make(map[string]reflect.Type),
	}
}

// WithEnvPrefix overrides the uppercase environment variable prefix.
func (c *Contract) WithEnvPrefix(prefix string) *Contract {
	c.envPrefix = prefix
	return c
}

// WithAppFolder overrides the session discovery folder name.
func (c *Contract) WithAppFolder(folder string) *Contract {
	c.appFolder = folder
	return c
}

// builtinIRNames lists type names reserved by SchemaIr.
var builtinIRNames = map[string]bool{
	"bool": true, "i32": true, "i64": true, "u32": true, "u64": true,
	"f32": true, "f64": true, "string": true, "bytes": true,
	"JsonValue": true, "BlobRef": true, "TensorRef": true,
	"List": true, "Map": true, "Option": true,
}

// special reflect types recognized directly as built-in Vivarium wire types.
var (
	requestContextPtrType = reflect.TypeOf((*RequestContext)(nil))
	errorInterfaceType    = reflect.TypeOf((*error)(nil)).Elem()
	rawMessageType        = reflect.TypeOf(json.RawMessage(nil))
	blobRefType           = reflect.TypeOf(BlobRef{})
	tensorRefType         = reflect.TypeOf(TensorRef{})
)

// recordErr records the first registration error encountered on the contract.
func (c *Contract) recordErr(err error) {
	if c.err == nil && err != nil {
		c.err = err
	}
}

// claimType reserves an IR type name for typ, flagging built-in or cross-type collisions.
func (c *Contract) claimType(name string, typ reflect.Type) bool {
	if builtinIRNames[name] {
		c.recordErr(fmt.Errorf("vivarium: type name '%s' collides with built-in type", name))
		return false
	}
	if prev, ok := c.claimed[name]; ok {
		if prev != typ {
			c.recordErr(fmt.Errorf("vivarium: duplicate IR type name '%s' for %s and %s", name, prev, typ))
		}
		return false
	}
	c.claimed[name] = typ
	return true
}

// RegisterEnum registers an int32-backed Go enum type and its member names on c.
func RegisterEnum[T ~int32](c *Contract, name string, members ...EnumMember[T]) *Contract {
	t := reflect.TypeOf((*T)(nil)).Elem()
	if len(members) == 0 {
		c.recordErr(fmt.Errorf("vivarium: enum '%s' must declare at least one member", name))
		return c
	}
	if !c.claimType(name, t) {
		return c
	}
	info := &enumInfo{
		name:   name,
		typ:    t,
		byVal:  make(map[int32]string, len(members)),
		byName: make(map[string]int32, len(members)),
	}
	irMembers := make([]irEnumMember, 0, len(members))
	for _, m := range members {
		val := int32(m.Value)
		if _, dup := info.byVal[val]; dup {
			c.recordErr(fmt.Errorf("vivarium: duplicate discriminant %d in enum '%s'", val, name))
			return c
		}
		if _, dup := info.byName[m.Name]; dup {
			c.recordErr(fmt.Errorf("vivarium: duplicate member '%s' in enum '%s'", m.Name, name))
			return c
		}
		info.byVal[val] = m.Name
		info.byName[m.Name] = val
		irMembers = append(irMembers, irEnumMember{Name: m.Name, Value: val})
	}
	c.enums[t] = info
	c.schema.Enums = append(c.schema.Enums, irEnum{Name: name, Members: irMembers})
	return c
}

// RegisterUnion registers an interface-backed tagged union ("kind" discriminator) on c.
func RegisterUnion[U any](c *Contract, name string, variants ...VariantSpec) *Contract {
	ifaceType := reflect.TypeOf((*U)(nil)).Elem()
	if ifaceType.Kind() != reflect.Interface {
		c.recordErr(fmt.Errorf("vivarium: union '%s' type parameter must be an interface, got %s", name, ifaceType))
		return c
	}
	if len(variants) == 0 {
		c.recordErr(fmt.Errorf("vivarium: union '%s' must declare at least one variant", name))
		return c
	}
	if !c.claimType(name, ifaceType) {
		return c
	}
	info := &unionInfo{
		name:          name,
		ifaceType:     ifaceType,
		variants:      make(map[string]reflect.Type, len(variants)),
		variantFields: make(map[string]*structInfo, len(variants)),
		byType:        make(map[reflect.Type]string, len(variants)),
	}
	irVars := make([]irUnionVariant, 0, len(variants))
	for _, vs := range variants {
		if !vs.typ.Implements(ifaceType) {
			c.recordErr(fmt.Errorf("vivarium: union '%s' variant '%s' (%s) does not implement %s", name, vs.tag, vs.typ, ifaceType))
			return c
		}
		if _, dup := info.variants[vs.tag]; dup {
			c.recordErr(fmt.Errorf("vivarium: duplicate variant tag '%s' in union '%s'", vs.tag, name))
			return c
		}
		info.variants[vs.tag] = vs.typ
		info.byType[vs.typ] = vs.tag
		fields, err := c.extractStructFields(vs.typ, true)
		if err != nil {
			c.recordErr(err)
			return c
		}
		vi := &structInfo{name: vs.tag, typ: vs.typ, fields: fields}
		info.variantFields[vs.tag] = vi
		// Keep variant lookup isolated from c.structs so standalone DTOs never gain spurious "kind" tags.
		if prev, exists := c.faultVariants[vs.typ]; exists {
			prev.ambiguous = true
		} else {
			c.faultVariants[vs.typ] = &faultVariantInfo{tag: vs.tag, info: vi}
		}
		irFields := make([]irField, 0, len(fields))
		for _, f := range fields {
			irFields = append(irFields, irField{
				Name:    f.wireName,
				Type:    c.typeIR(f.typ, false),
				Default: f.defaultIR,
			})
		}
		irVars = append(irVars, irUnionVariant{Name: vs.tag, Fields: irFields})
	}
	c.unions[ifaceType] = info
	c.schema.Unions = append(c.schema.Unions, irUnion{Name: name, Variants: irVars})
	return c
}

// RegisterEvent declares a broadcast event topic and payload type on c.
func RegisterEvent[P any](c *Contract, topic string, summary string) *Contract {
	ns, name, err := splitWireNameGo(topic)
	if err != nil {
		c.recordErr(err)
		return c
	}
	if _, exists := c.events[topic]; exists {
		c.recordErr(fmt.Errorf("vivarium: duplicate event topic '%s'", topic))
		return c
	}
	pt := reflect.TypeOf((*P)(nil)).Elem()
	if err := c.registerType(pt, false); err != nil {
		c.recordErr(err)
		return c
	}
	c.events[topic] = pt
	c.schema.Events = append(c.schema.Events, irEvent{
		Topic:       topic,
		Namespace:   ns,
		Name:        name,
		Summary:     summary,
		PayloadType: c.typeIR(pt, false),
	})
	return c
}

// PublishEvent encodes payload using the contract's wire encoder and broadcasts it over host.
func (c *Contract) PublishEvent(host *Host, topic string, payload any) error {
	pt, ok := c.events[topic]
	if !ok {
		return fmt.Errorf("vivarium: unregistered event topic '%s'", topic)
	}
	val := reflect.ValueOf(payload)
	if !val.IsValid() {
		return fmt.Errorf("vivarium: nil payload for event '%s'", topic)
	}
	if !val.Type().AssignableTo(pt) {
		return fmt.Errorf("vivarium: event '%s' expects %s, got %s", topic, pt, val.Type())
	}
	encoded, err := c.encodeValue(val, pt)
	if err != nil {
		return err
	}
	raw, err := json.Marshal(encoded)
	if err != nil {
		return err
	}
	return host.PublishEventJSON(topic, raw)
}

// Command registers a state-mutating RPC command executed under the exclusive writer lane.
func (c *Contract) Command(wireName string, fn any, opts ...MethodOption) *Contract {
	c.registerMethod(false, wireName, fn, opts...)
	return c
}

// Query registers a read-only RPC query eligible for parallel reader execution.
func (c *Contract) Query(wireName string, fn any, opts ...MethodOption) *Contract {
	c.registerMethod(true, wireName, fn, opts...)
	return c
}

// registerMethod validates fn's signature, registers referenced types, and stores the dispatcher.
func (c *Contract) registerMethod(isQuery bool, wireName string, fn any, opts ...MethodOption) {
	ns, name, err := splitWireNameGo(wireName)
	if err != nil {
		c.recordErr(err)
		return
	}
	if _, exists := c.methods[wireName]; exists {
		c.recordErr(fmt.Errorf("vivarium: duplicate RPC method '%s'", wireName))
		return
	}
	fnVal := reflect.ValueOf(fn)
	if !fnVal.IsValid() || fnVal.Kind() != reflect.Func {
		c.recordErr(fmt.Errorf("vivarium: handler for '%s' must be a function", wireName))
		return
	}
	var cfg methodConfig
	for _, opt := range opts {
		if opt != nil {
			opt(&cfg)
		}
	}
	ft := fnVal.Type()
	startIdx := 0
	hasCtx := false
	if ft.NumIn() > 0 && ft.In(0) == requestContextPtrType {
		hasCtx = true
		startIdx = 1
	}
	argCount := ft.NumIn() - startIdx
	if len(cfg.params) != argCount {
		c.recordErr(fmt.Errorf("vivarium: method '%s' has %d wire parameter(s) but %d Arg option(s)", wireName, argCount, len(cfg.params)))
		return
	}

	argTypes := make([]reflect.Type, argCount)
	irParams := make([]irField, 0, argCount)
	seen := make(map[string]bool, argCount)
	for i := 0; i < argCount; i++ {
		at := ft.In(startIdx + i)
		ps := cfg.params[i]
		if seen[ps.name] {
			c.recordErr(fmt.Errorf("vivarium: duplicate parameter '%s' on '%s'", ps.name, wireName))
			return
		}
		seen[ps.name] = true
		if err := c.registerType(at, false); err != nil {
			c.recordErr(err)
			return
		}
		argTypes[i] = at
		var defIR map[string]any
		if ps.hasDefault {
			defIR, err = c.defaultValueIR(at, ps.defaultVal)
			if err != nil {
				c.recordErr(fmt.Errorf("vivarium: parameter '%s.%s': %w", wireName, ps.name, err))
				return
			}
		}
		irParams = append(irParams, irField{
			Name:    ps.name,
			Type:    c.typeIR(at, false),
			Default: defIR,
			Summary: ps.summary,
		})
	}

	var retIR map[string]any
	switch ft.NumOut() {
	case 0:
	case 1:
		if ft.Out(0) != errorInterfaceType {
			if err := c.registerType(ft.Out(0), false); err != nil {
				c.recordErr(err)
				return
			}
			retIR = c.typeIR(ft.Out(0), false)
		}
	case 2:
		if ft.Out(1) != errorInterfaceType {
			c.recordErr(fmt.Errorf("vivarium: second return value of '%s' must be error", wireName))
			return
		}
		if err := c.registerType(ft.Out(0), false); err != nil {
			c.recordErr(err)
			return
		}
		retIR = c.typeIR(ft.Out(0), false)
	default:
		c.recordErr(fmt.Errorf("vivarium: method '%s' must return (), error, R, or (R, error)", wireName))
		return
	}
	if isQuery && retIR == nil {
		c.recordErr(fmt.Errorf("vivarium: query '%s' must return a non-void value", wireName))
		return
	}

	var errName string
	if cfg.throwsType != nil {
		if err := c.registerType(cfg.throwsType, false); err != nil {
			c.recordErr(err)
			return
		}
		if info, ok := c.structs[cfg.throwsType]; ok {
			errName = info.name
		} else if info, ok := c.unions[cfg.throwsType]; ok {
			errName = info.name
		} else {
			c.recordErr(fmt.Errorf("vivarium: WithThrows type on '%s' must be a struct or registered union, got %s", wireName, cfg.throwsType))
			return
		}
	}

	kindStr := "command"
	if isQuery {
		kindStr = "query"
		c.queries[wireName] = true
	}
	c.schema.Methods = append(c.schema.Methods, irMethod{
		WireName:   wireName,
		Namespace:  ns,
		Name:       name,
		Kind:       kindStr,
		Summary:    cfg.summary,
		Params:     irParams,
		ReturnType: retIR,
		ErrorType:  errName,
	})
	c.methods[wireName] = &methodEntry{
		wireName:   wireName,
		isQuery:    isQuery,
		fn:         fnVal,
		hasCtx:     hasCtx,
		argTypes:   argTypes,
		params:     cfg.params,
		throwsType: cfg.throwsType,
	}
}

// SchemaJSON validates and serializes the contract's normalized SchemaIr JSON ("0.1").
func (c *Contract) SchemaJSON() (string, error) {
	if c.err != nil {
		return "", c.err
	}
	c.schema.EnvPrefix = c.envPrefix
	c.schema.AppFolder = c.appFolder
	raw, err := json.Marshal(c.schema)
	if err != nil {
		return "", err
	}
	return string(raw), nil
}

// ExportPythonSDK writes the zero-dependency Python guest SDK generated from this contract.
func (c *Contract) ExportPythonSDK(outDir string) error {
	schemaJSON, err := c.SchemaJSON()
	if err != nil {
		return err
	}
	return ExportPythonSDK(schemaJSON, outDir)
}

// IsQuery reports whether method is registered as a read-only query.
func (c *Contract) IsQuery(method string) bool {
	return c.queries[method]
}

// Fault wraps a typed struct or registered union interface E into a wire-encoded *RpcError.
func Fault[E any](c *Contract, detail E, message string) *RpcError {
	targetType := reflect.TypeOf((*E)(nil)).Elem()
	val := reflect.ValueOf(&detail).Elem()
	if (targetType.Kind() == reflect.Interface || targetType.Kind() == reflect.Ptr) && val.IsNil() {
		return NewRpcError(ErrValidationError, message)
	}
	encoded, err := c.encodeValue(val, targetType)
	if err != nil {
		return NewRpcError(ErrInternalError, fmt.Sprintf("failed to encode domain error: %v", err))
	}
	data, err := json.Marshal(encoded)
	if err != nil {
		return NewRpcError(ErrInternalError, fmt.Sprintf("failed to serialize domain error: %v", err))
	}
	return &RpcError{
		Code:     ErrValidationError,
		Message:  message,
		DataJSON: data,
	}
}

// Fault wraps a typed struct or unambiguous union variant struct into a wire-encoded *RpcError.
func (c *Contract) Fault(detail any, message string) *RpcError {
	if detail == nil {
		return NewRpcError(ErrValidationError, message)
	}
	val := reflect.ValueOf(detail)
	for val.Kind() == reflect.Ptr {
		if val.IsNil() {
			return NewRpcError(ErrValidationError, message)
		}
		val = val.Elem()
	}
	fv, isVariant := c.faultVariants[val.Type()]
	_, isStruct := c.structs[val.Type()]
	if isVariant && (fv.ambiguous || isStruct) {
		return NewRpcError(
			ErrInternalError,
			fmt.Sprintf("ambiguous fault type %s: use vivarium.Fault[E](contract, detail, message)", val.Type()),
		)
	}
	var encoded any
	var err error
	if isVariant {
		obj := make(map[string]any, len(fv.info.fields)+1)
		obj["kind"] = fv.tag
		for _, f := range fv.info.fields {
			var fEnc any
			fEnc, err = c.encodeValue(val.Field(f.index), f.typ)
			if err != nil {
				break
			}
			obj[f.wireName] = fEnc
		}
		encoded = obj
	} else {
		encoded, err = c.encodeValue(val, val.Type())
	}
	if err != nil {
		return NewRpcError(ErrInternalError, fmt.Sprintf("failed to encode domain error: %v", err))
	}
	data, err := json.Marshal(encoded)
	if err != nil {
		return NewRpcError(ErrInternalError, fmt.Sprintf("failed to serialize domain error: %v", err))
	}
	return &RpcError{
		Code:     ErrValidationError,
		Message:  message,
		DataJSON: data,
	}
}

// NewHost constructs an unstarted Vivarium Host bound to this contract's SchemaJSON and Dispatch.
func (c *Contract) NewHost(options *HostOptions, txHandler TransactionHandler) (*Host, error) {
	schemaJSON, err := c.SchemaJSON()
	if err != nil {
		return nil, err
	}
	return NewHost(schemaJSON, c.Dispatch, options, txHandler)
}

// Dispatch decodes payload with UseNumber() precision and invokes the matching handler method.
func (c *Contract) Dispatch(ctx *RequestContext, method string, payload []byte) ([]byte, error) {
	if c.err != nil {
		return nil, NewRpcError(ErrInternalError, c.err.Error())
	}
	entry, ok := c.methods[method]
	if !ok {
		return nil, NewRpcError(ErrMethodNotFound, fmt.Sprintf("unknown method '%s'", method))
	}

	params := make(map[string]any)
	if len(bytes.TrimSpace(payload)) > 0 {
		rawVal, err := decodeLosslessJSONGo(payload)
		if err != nil {
			return nil, NewRpcError(ErrInvalidParams, err.Error())
		}
		if rawVal != nil {
			obj, ok := rawVal.(map[string]any)
			if !ok {
				return nil, NewRpcError(ErrInvalidParams, "RPC params must be a JSON object")
			}
			params = obj
		}
	}

	callArgs := make([]reflect.Value, 0, len(entry.argTypes)+1)
	if entry.hasCtx {
		callArgs = append(callArgs, reflect.ValueOf(ctx))
	}
	for i, ps := range entry.params {
		at := entry.argTypes[i]
		raw, exists := params[ps.name]
		if !exists {
			if !ps.hasDefault {
				return nil, NewRpcError(ErrInvalidParams, fmt.Sprintf("missing parameter '%s'", ps.name))
			}
			defV, err := coerceDefaultValue(ps.defaultVal, at)
			if err != nil {
				return nil, NewRpcError(ErrInternalError, err.Error())
			}
			callArgs = append(callArgs, defV)
			continue
		}
		if raw == nil && ps.hasDefault && at.Kind() != reflect.Ptr && at != rawMessageType {
			defV, err := coerceDefaultValue(ps.defaultVal, at)
			if err != nil {
				return nil, NewRpcError(ErrInternalError, err.Error())
			}
			callArgs = append(callArgs, defV)
			continue
		}
		decoded, err := c.decodeValue(raw, at)
		if err != nil {
			return nil, NewRpcError(ErrInvalidParams, fmt.Sprintf("parameter '%s': %v", ps.name, err))
		}
		callArgs = append(callArgs, decoded)
	}

	results := entry.fn.Call(callArgs)
	var outVal reflect.Value
	var outErr error
	switch len(results) {
	case 0:
		return []byte("null"), nil
	case 1:
		if entry.fn.Type().Out(0) == errorInterfaceType {
			if !results[0].IsNil() {
				outErr = results[0].Interface().(error)
			}
		} else {
			outVal = results[0]
		}
	case 2:
		outVal = results[0]
		if !results[1].IsNil() {
			outErr = results[1].Interface().(error)
		}
	}
	if outErr != nil {
		if errors.Is(outErr, context.Canceled) || errors.Is(outErr, context.DeadlineExceeded) {
			// Preserve cancellation sentinels so Host.handleEvent maps them to -32003.
			return nil, outErr
		}
		var rpcErr *RpcError
		if errors.As(outErr, &rpcErr) {
			return nil, rpcErr
		}
		return nil, NewRpcError(ErrInternalError, outErr.Error())
	}
	if !outVal.IsValid() {
		return []byte("null"), nil
	}
	encoded, err := c.encodeValue(outVal, outVal.Type())
	if err != nil {
		return nil, NewRpcError(ErrInternalError, err.Error())
	}
	return json.Marshal(encoded)
}

// registerType registers a Go reflect.Type and any nested DTOs into c.
func (c *Contract) registerType(t reflect.Type, inOption bool) error {
	if t == rawMessageType || t == blobRefType || t == tensorRefType {
		return nil
	}
	if t.Kind() == reflect.Ptr {
		if inOption {
			return fmt.Errorf("vivarium: nested Option<Option<T>> is not supported (%s)", t)
		}
		return c.registerType(t.Elem(), true)
	}
	if _, ok := c.enums[t]; ok {
		return nil
	}
	if _, ok := c.unions[t]; ok {
		return nil
	}
	switch t.Kind() {
	case reflect.Bool, reflect.Int32, reflect.Int64, reflect.Uint32, reflect.Uint64, reflect.Float32, reflect.Float64, reflect.String:
		return nil
	case reflect.Slice:
		if t.Elem().Kind() == reflect.Uint8 {
			return nil
		}
		return c.registerType(t.Elem(), false)
	case reflect.Map:
		if t.Key().Kind() != reflect.String {
			return fmt.Errorf("vivarium: map keys must be string, got %s", t)
		}
		return c.registerType(t.Elem(), false)
	case reflect.Struct:
		if _, ok := c.structs[t]; ok {
			return nil
		}
		name := t.Name()
		if name == "" {
			return fmt.Errorf("vivarium: anonymous struct types are not supported")
		}
		if !c.claimType(name, t) {
			return c.err
		}
		// Reserve entry before recursing so List<Self> / Map<string, Self> cycles terminate.
		info := &structInfo{name: name, typ: t}
		c.structs[t] = info
		fields, err := c.extractStructFields(t, false)
		if err != nil {
			return err
		}
		info.fields = fields
		irFields := make([]irField, 0, len(fields))
		for _, f := range fields {
			irFields = append(irFields, irField{
				Name:    f.wireName,
				Type:    c.typeIR(f.typ, false),
				Default: f.defaultIR,
			})
		}
		c.schema.Structs = append(c.schema.Structs, irStruct{Name: name, Fields: irFields})
		return nil
	default:
		return fmt.Errorf("vivarium: unsupported Go type %s", t)
	}
}

// extractStructFields inspects exported struct fields, json names, and vivarium:"default=..." tags.
func (c *Contract) extractStructFields(t reflect.Type, forbidKind bool) ([]structFieldMeta, error) {
	out := make([]structFieldMeta, 0, t.NumField())
	seen := make(map[string]bool, t.NumField())
	for i := 0; i < t.NumField(); i++ {
		sf := t.Field(i)
		if !sf.IsExported() {
			continue
		}
		wireName := toSnakeCaseGo(sf.Name)
		if tag, ok := sf.Tag.Lookup("json"); ok {
			part := strings.Split(tag, ",")[0]
			if part == "-" {
				continue
			}
			if part != "" {
				wireName = part
			}
		}
		if forbidKind && wireName == "kind" {
			return nil, fmt.Errorf("vivarium: union variant '%s' field cannot be named 'kind'", t.Name())
		}
		if seen[wireName] {
			return nil, fmt.Errorf("vivarium: duplicate field '%s' on struct %s", wireName, t.Name())
		}
		seen[wireName] = true
		if err := c.registerType(sf.Type, false); err != nil {
			return nil, err
		}
		meta := structFieldMeta{
			index:    i,
			wireName: wireName,
			typ:      sf.Type,
		}
		if vtag, ok := sf.Tag.Lookup("vivarium"); ok && strings.HasPrefix(vtag, "default=") {
			rawDef := strings.TrimPrefix(vtag, "default=")
			defVal, defIR, err := c.parseTagDefault(sf.Type, rawDef)
			if err != nil {
				return nil, fmt.Errorf("vivarium: field %s.%s default '%s': %w", t.Name(), sf.Name, rawDef, err)
			}
			meta.hasDefault = true
			meta.defaultVal = defVal
			meta.defaultIR = defIR
		}
		out = append(out, meta)
	}
	return out, nil
}

// parseTagDefault parses a vivarium:"default=..." struct tag literal against field type t.
func (c *Contract) parseTagDefault(t reflect.Type, raw string) (any, map[string]any, error) {
	if t.Kind() == reflect.Ptr {
		if raw == "none" || raw == "null" {
			return nil, map[string]any{"kind": "none"}, nil
		}
		innerVal, innerIR, err := c.parseTagDefault(t.Elem(), raw)
		if err != nil {
			return nil, nil, err
		}
		ptr := reflect.New(t.Elem())
		ptr.Elem().Set(reflect.ValueOf(innerVal).Convert(t.Elem()))
		return ptr.Interface(), innerIR, nil
	}
	if ei, ok := c.enums[t]; ok {
		if val, found := ei.byName[raw]; found {
			ev := reflect.ValueOf(val).Convert(t).Interface()
			return ev, map[string]any{
				"kind": "enum_variant",
				"value": map[string]any{
					"enum":      ei.name,
					"member":    raw,
					"int_value": val,
				},
			}, nil
		}
		parsed, err := strconv.ParseInt(raw, 10, 32)
		if err != nil {
			return nil, nil, fmt.Errorf("unknown enum member '%s'", raw)
		}
		mname, found := ei.byVal[int32(parsed)]
		if !found {
			return nil, nil, fmt.Errorf("unknown enum discriminant %d", parsed)
		}
		ev := reflect.ValueOf(int32(parsed)).Convert(t).Interface()
		return ev, map[string]any{
			"kind": "enum_variant",
			"value": map[string]any{
				"enum":      ei.name,
				"member":    mname,
				"int_value": int32(parsed),
			},
		}, nil
	}
	switch t.Kind() {
	case reflect.Bool:
		b, err := strconv.ParseBool(raw)
		if err != nil {
			return nil, nil, err
		}
		return b, map[string]any{"kind": "bool", "value": b}, nil
	case reflect.Int32:
		n, err := strconv.ParseInt(raw, 10, 32)
		if err != nil {
			return nil, nil, err
		}
		return int32(n), map[string]any{"kind": "int", "value": n}, nil
	case reflect.Int64:
		n, err := strconv.ParseInt(raw, 10, 64)
		if err != nil {
			return nil, nil, err
		}
		return n, map[string]any{"kind": "int", "value": n}, nil
	case reflect.Uint32:
		n, err := strconv.ParseUint(raw, 10, 32)
		if err != nil {
			return nil, nil, err
		}
		return uint32(n), map[string]any{"kind": "int", "value": int64(n)}, nil
	case reflect.Uint64:
		n, err := strconv.ParseUint(raw, 10, 64)
		if err != nil {
			return nil, nil, err
		}
		if n <= math.MaxInt64 {
			return n, map[string]any{"kind": "int", "value": int64(n)}, nil
		}
		return n, map[string]any{"kind": "uint", "value": n}, nil
	case reflect.Float32:
		f, err := strconv.ParseFloat(raw, 32)
		if err != nil || math.IsNaN(f) || math.IsInf(f, 0) {
			return nil, nil, errors.New("float default must be finite")
		}
		return float32(f), map[string]any{"kind": "float", "value": f}, nil
	case reflect.Float64:
		f, err := strconv.ParseFloat(raw, 64)
		if err != nil || math.IsNaN(f) || math.IsInf(f, 0) {
			return nil, nil, errors.New("float default must be finite")
		}
		return f, map[string]any{"kind": "float", "value": f}, nil
	case reflect.String:
		return raw, map[string]any{"kind": "string", "value": raw}, nil
	case reflect.Slice:
		if t.Elem().Kind() != reflect.Uint8 && raw == "[]" {
			return reflect.MakeSlice(t, 0, 0).Interface(), map[string]any{"kind": "empty_list"}, nil
		}
	}
	return nil, nil, fmt.Errorf("unsupported default for %s", t)
}

// typeIR returns the normalized TypeRefIr JSON map for a registered Go reflect.Type.
func (c *Contract) typeIR(t reflect.Type, _ bool) map[string]any {
	if t == rawMessageType {
		return map[string]any{"kind": "json_value"}
	}
	if t == blobRefType {
		return map[string]any{"kind": "blob_ref"}
	}
	if t == tensorRefType {
		return map[string]any{"kind": "tensor_ref"}
	}
	if t.Kind() == reflect.Ptr {
		return map[string]any{"kind": "option", "inner": c.typeIR(t.Elem(), true)}
	}
	if ei, ok := c.enums[t]; ok {
		return map[string]any{"kind": "enum", "name": ei.name}
	}
	if ui, ok := c.unions[t]; ok {
		return map[string]any{"kind": "union", "name": ui.name}
	}
	if si, ok := c.structs[t]; ok {
		return map[string]any{"kind": "struct", "name": si.name}
	}
	switch t.Kind() {
	case reflect.Bool:
		return map[string]any{"kind": "bool"}
	case reflect.Int32:
		return map[string]any{"kind": "i32"}
	case reflect.Int64:
		return map[string]any{"kind": "i64"}
	case reflect.Uint32:
		return map[string]any{"kind": "u32"}
	case reflect.Uint64:
		return map[string]any{"kind": "u64"}
	case reflect.Float32:
		return map[string]any{"kind": "f32"}
	case reflect.Float64:
		return map[string]any{"kind": "f64"}
	case reflect.String:
		return map[string]any{"kind": "string"}
	case reflect.Slice:
		if t.Elem().Kind() == reflect.Uint8 {
			return map[string]any{"kind": "bytes"}
		}
		return map[string]any{"kind": "list", "element": c.typeIR(t.Elem(), false)}
	case reflect.Map:
		return map[string]any{"kind": "map", "value": c.typeIR(t.Elem(), false)}
	default:
		return map[string]any{"kind": "json_value"}
	}
}

// defaultValueIR converts a Go ArgDefault value into its normalized DefaultValueIr JSON object.
func (c *Contract) defaultValueIR(t reflect.Type, val any) (map[string]any, error) {
	if t.Kind() == reflect.Ptr {
		if val == nil {
			return map[string]any{"kind": "none"}, nil
		}
		rv := reflect.ValueOf(val)
		if rv.Kind() == reflect.Ptr {
			if rv.IsNil() {
				return map[string]any{"kind": "none"}, nil
			}
			return c.defaultValueIR(t.Elem(), rv.Elem().Interface())
		}
		return c.defaultValueIR(t.Elem(), val)
	}
	if val == nil {
		return nil, errors.New("nil default requires a pointer (Option<T>) type")
	}
	if ei, ok := c.enums[t]; ok {
		rv := reflect.ValueOf(val)
		if !rv.Type().ConvertibleTo(reflect.TypeOf(int32(0))) {
			return nil, fmt.Errorf("expected enum %s default", ei.name)
		}
		disc := int32(rv.Int())
		member, found := ei.byVal[disc]
		if !found {
			return nil, fmt.Errorf("unknown enum %s discriminant %d", ei.name, disc)
		}
		return map[string]any{
			"kind": "enum_variant",
			"value": map[string]any{
				"enum":      ei.name,
				"member":    member,
				"int_value": disc,
			},
		}, nil
	}
	switch t.Kind() {
	case reflect.Bool:
		b, ok := val.(bool)
		if !ok {
			return nil, errors.New("expected bool default")
		}
		return map[string]any{"kind": "bool", "value": b}, nil
	case reflect.Int32:
		v := reflect.ValueOf(val)
		if !v.CanInt() {
			return nil, errors.New("expected int32 default")
		}
		return map[string]any{"kind": "int", "value": v.Int()}, nil
	case reflect.Int64:
		v := reflect.ValueOf(val)
		if !v.CanInt() {
			return nil, errors.New("expected int64 default")
		}
		return map[string]any{"kind": "int", "value": v.Int()}, nil
	case reflect.Uint32:
		v := reflect.ValueOf(val)
		if !v.CanUint() {
			return nil, errors.New("expected uint32 default")
		}
		return map[string]any{"kind": "int", "value": int64(v.Uint())}, nil
	case reflect.Uint64:
		v := reflect.ValueOf(val)
		if !v.CanUint() {
			return nil, errors.New("expected uint64 default")
		}
		u := v.Uint()
		if u <= math.MaxInt64 {
			return map[string]any{"kind": "int", "value": int64(u)}, nil
		}
		return map[string]any{"kind": "uint", "value": u}, nil
	case reflect.Float32, reflect.Float64:
		v := reflect.ValueOf(val)
		if !v.CanFloat() {
			return nil, errors.New("expected float default")
		}
		f := v.Float()
		if math.IsNaN(f) || math.IsInf(f, 0) {
			return nil, errors.New("floating-point default must be finite")
		}
		return map[string]any{"kind": "float", "value": f}, nil
	case reflect.String:
		s, ok := val.(string)
		if !ok {
			return nil, errors.New("expected string default")
		}
		return map[string]any{"kind": "string", "value": s}, nil
	case reflect.Slice:
		rv := reflect.ValueOf(val)
		if t.Elem().Kind() != reflect.Uint8 && rv.Kind() == reflect.Slice && rv.Len() == 0 {
			return map[string]any{"kind": "empty_list"}, nil
		}
	}
	return nil, fmt.Errorf("unsupported default value for %s", t)
}

// coerceDefaultValue converts a stored Go default literal into a reflect.Value matching t.
func coerceDefaultValue(val any, t reflect.Type) (reflect.Value, error) {
	if t.Kind() == reflect.Ptr {
		if val == nil {
			return reflect.Zero(t), nil
		}
		rv := reflect.ValueOf(val)
		if rv.Type().AssignableTo(t) {
			return rv, nil
		}
		elem, err := coerceDefaultValue(val, t.Elem())
		if err != nil {
			return reflect.Value{}, err
		}
		ptr := reflect.New(t.Elem())
		ptr.Elem().Set(elem)
		return ptr, nil
	}
	if val == nil {
		return reflect.Value{}, fmt.Errorf("nil default cannot satisfy non-pointer %s", t)
	}
	rv := reflect.ValueOf(val)
	// Return a fresh zero-capacity slice so defaulted slice arguments never alias across calls.
	if t.Kind() == reflect.Slice && t.Elem().Kind() != reflect.Uint8 && rv.Kind() == reflect.Slice && rv.Len() == 0 {
		return reflect.MakeSlice(t, 0, 0), nil
	}
	if rv.Type().AssignableTo(t) {
		return rv, nil
	}
	if rv.Type().ConvertibleTo(t) {
		return rv.Convert(t), nil
	}
	return reflect.Value{}, fmt.Errorf("default %T is incompatible with %s", val, t)
}

// encodeValue recursively converts a Go value into JSON-marshalable primitives with Base64 bytes
// and tagged union "kind" discriminators.
func (c *Contract) encodeValue(v reflect.Value, t reflect.Type) (any, error) {
	if t == rawMessageType {
		if !v.IsValid() || v.IsNil() {
			return json.RawMessage("null"), nil
		}
		return v.Interface().(json.RawMessage), nil
	}
	if t == blobRefType || t == tensorRefType {
		return v.Interface(), nil
	}
	if t.Kind() == reflect.Ptr {
		if v.IsNil() {
			return nil, nil
		}
		return c.encodeValue(v.Elem(), t.Elem())
	}
	if _, ok := c.enums[t]; ok {
		return int32(v.Int()), nil
	}
	if ui, ok := c.unions[t]; ok {
		if v.IsNil() {
			return nil, fmt.Errorf("nil union value for %s", ui.name)
		}
		inner := v.Elem()
		if inner.Kind() == reflect.Ptr {
			inner = inner.Elem()
		}
		tag, found := ui.byType[inner.Type()]
		if !found {
			return nil, fmt.Errorf("unknown variant %s for union %s", inner.Type(), ui.name)
		}
		si := ui.variantFields[tag]
		obj := make(map[string]any, len(si.fields)+1)
		obj["kind"] = tag
		for _, f := range si.fields {
			enc, err := c.encodeValue(inner.Field(f.index), f.typ)
			if err != nil {
				return nil, err
			}
			obj[f.wireName] = enc
		}
		return obj, nil
	}
	if si, ok := c.structs[t]; ok {
		obj := make(map[string]any, len(si.fields))
		for _, f := range si.fields {
			enc, err := c.encodeValue(v.Field(f.index), f.typ)
			if err != nil {
				return nil, err
			}
			obj[f.wireName] = enc
		}
		return obj, nil
	}
	switch t.Kind() {
	case reflect.Bool, reflect.Int32, reflect.Int64, reflect.Uint32, reflect.Uint64, reflect.Float32, reflect.Float64, reflect.String:
		return v.Interface(), nil
	case reflect.Slice:
		if t.Elem().Kind() == reflect.Uint8 {
			if v.IsNil() {
				return "", nil
			}
			return base64.StdEncoding.EncodeToString(v.Bytes()), nil
		}
		out := make([]any, v.Len())
		for i := 0; i < v.Len(); i++ {
			enc, err := c.encodeValue(v.Index(i), t.Elem())
			if err != nil {
				return nil, err
			}
			out[i] = enc
		}
		return out, nil
	case reflect.Map:
		out := make(map[string]any, v.Len())
		iter := v.MapRange()
		for iter.Next() {
			enc, err := c.encodeValue(iter.Value(), t.Elem())
			if err != nil {
				return nil, err
			}
			out[iter.Key().String()] = enc
		}
		return out, nil
	default:
		return v.Interface(), nil
	}
}

// decodeValue recursively validates and decodes a json.Number-preserving value into reflect.Type t.
func (c *Contract) decodeValue(raw any, t reflect.Type) (reflect.Value, error) {
	if t == rawMessageType {
		b, err := json.Marshal(raw)
		if err != nil {
			return reflect.Value{}, err
		}
		return reflect.ValueOf(json.RawMessage(b)), nil
	}
	if t == blobRefType {
		return decodeBlobRefStrict(raw)
	}
	if t == tensorRefType {
		return decodeTensorRefStrict(raw)
	}
	if t.Kind() == reflect.Ptr {
		if raw == nil {
			return reflect.Zero(t), nil
		}
		elem, err := c.decodeValue(raw, t.Elem())
		if err != nil {
			return reflect.Value{}, err
		}
		ptr := reflect.New(t.Elem())
		ptr.Elem().Set(elem)
		return ptr, nil
	}
	if raw == nil {
		return reflect.Value{}, fmt.Errorf("expected %s, got null", t)
	}
	if ei, ok := c.enums[t]; ok {
		n, err := parseStrictInt64(raw)
		if err != nil || n < math.MinInt32 || n > math.MaxInt32 {
			return reflect.Value{}, fmt.Errorf("expected int32 discriminant for %s", ei.name)
		}
		if _, exists := ei.byVal[int32(n)]; !exists {
			return reflect.Value{}, fmt.Errorf("unknown discriminant %d for enum %s", n, ei.name)
		}
		return reflect.ValueOf(int32(n)).Convert(t), nil
	}
	if ui, ok := c.unions[t]; ok {
		obj, ok := raw.(map[string]any)
		if !ok {
			return reflect.Value{}, fmt.Errorf("expected JSON object for union %s", ui.name)
		}
		kindRaw, exists := obj["kind"]
		if !exists {
			return reflect.Value{}, fmt.Errorf("missing 'kind' discriminator on union %s", ui.name)
		}
		kindStr, ok := kindRaw.(string)
		if !ok {
			return reflect.Value{}, fmt.Errorf("'kind' discriminator on union %s must be a string", ui.name)
		}
		varType, found := ui.variants[kindStr]
		if !found {
			return reflect.Value{}, fmt.Errorf("unknown variant '%s' on union %s", kindStr, ui.name)
		}
		v, err := c.decodeStructInfo(obj, varType, ui.variantFields[kindStr])
		if err != nil {
			return reflect.Value{}, err
		}
		return v, nil
	}
	if si, ok := c.structs[t]; ok {
		obj, ok := raw.(map[string]any)
		if !ok {
			return reflect.Value{}, fmt.Errorf("expected JSON object for struct %s", t.Name())
		}
		return c.decodeStructInfo(obj, t, si)
	}
	switch t.Kind() {
	case reflect.Bool:
		b, ok := raw.(bool)
		if !ok {
			return reflect.Value{}, errors.New("expected JSON boolean")
		}
		return reflect.ValueOf(b), nil
	case reflect.Int32:
		n, err := parseStrictInt64(raw)
		if err != nil || n < math.MinInt32 || n > math.MaxInt32 {
			return reflect.Value{}, errors.New("expected in-range int32")
		}
		return reflect.ValueOf(int32(n)), nil
	case reflect.Int64:
		n, err := parseStrictInt64(raw)
		if err != nil {
			return reflect.Value{}, err
		}
		return reflect.ValueOf(n), nil
	case reflect.Uint32:
		n, err := parseStrictUint64(raw)
		if err != nil || n > math.MaxUint32 {
			return reflect.Value{}, errors.New("expected in-range uint32")
		}
		return reflect.ValueOf(uint32(n)), nil
	case reflect.Uint64:
		n, err := parseStrictUint64(raw)
		if err != nil {
			return reflect.Value{}, err
		}
		return reflect.ValueOf(n), nil
	case reflect.Float32:
		f, err := parseStrictFloat64(raw)
		if err != nil {
			return reflect.Value{}, err
		}
		return reflect.ValueOf(float32(f)), nil
	case reflect.Float64:
		f, err := parseStrictFloat64(raw)
		if err != nil {
			return reflect.Value{}, err
		}
		return reflect.ValueOf(f), nil
	case reflect.String:
		s, ok := raw.(string)
		if !ok {
			return reflect.Value{}, errors.New("expected JSON string")
		}
		return reflect.ValueOf(s), nil
	case reflect.Slice:
		if t.Elem().Kind() == reflect.Uint8 {
			s, ok := raw.(string)
			if !ok {
				return reflect.Value{}, errors.New("expected Base64 JSON string for bytes")
			}
			b, err := base64.StdEncoding.DecodeString(s)
			if err != nil {
				return reflect.Value{}, fmt.Errorf("invalid base64: %w", err)
			}
			return reflect.ValueOf(b), nil
		}
		arr, ok := raw.([]any)
		if !ok {
			return reflect.Value{}, errors.New("expected JSON array")
		}
		out := reflect.MakeSlice(t, len(arr), len(arr))
		for i, item := range arr {
			dv, err := c.decodeValue(item, t.Elem())
			if err != nil {
				return reflect.Value{}, fmt.Errorf("[%d]: %w", i, err)
			}
			out.Index(i).Set(dv)
		}
		return out, nil
	case reflect.Map:
		obj, ok := raw.(map[string]any)
		if !ok {
			return reflect.Value{}, errors.New("expected JSON object for map")
		}
		out := reflect.MakeMapWithSize(t, len(obj))
		for k, item := range obj {
			dv, err := c.decodeValue(item, t.Elem())
			if err != nil {
				return reflect.Value{}, fmt.Errorf("['%s']: %w", k, err)
			}
			out.SetMapIndex(reflect.ValueOf(k), dv)
		}
		return out, nil
	default:
		return reflect.Value{}, fmt.Errorf("unsupported target type %s", t)
	}
}

// decodeStructInfo populates a struct reflect.Value from obj using si while applying defaults
// and rejecting missing required fields.
func (c *Contract) decodeStructInfo(obj map[string]any, t reflect.Type, si *structInfo) (reflect.Value, error) {
	out := reflect.New(t).Elem()
	for _, f := range si.fields {
		raw, exists := obj[f.wireName]
		if !exists {
			if f.hasDefault {
				dv, err := coerceDefaultValue(f.defaultVal, f.typ)
				if err != nil {
					return reflect.Value{}, err
				}
				out.Field(f.index).Set(dv)
				continue
			}
			if f.typ.Kind() == reflect.Ptr {
				continue
			}
			return reflect.Value{}, fmt.Errorf("missing required field '%s' on %s", f.wireName, si.name)
		}
		dv, err := c.decodeValue(raw, f.typ)
		if err != nil {
			return reflect.Value{}, fmt.Errorf("field '%s': %w", f.wireName, err)
		}
		out.Field(f.index).Set(dv)
	}
	return out, nil
}

// decodeLosslessJSONGo decodes JSON with UseNumber() so 64-bit integers never degrade via float64.
func decodeLosslessJSONGo(data []byte) (any, error) {
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.UseNumber()
	var val any
	if err := dec.Decode(&val); err != nil {
		return nil, fmt.Errorf("invalid JSON: %w", err)
	}
	// Reject trailing garbage tokens after the top-level JSON value.
	var extra any
	if err := dec.Decode(&extra); err != io.EOF {
		return nil, errors.New("unexpected trailing tokens in JSON payload")
	}
	return val, nil
}

// parseStrictInt64 parses an exact signed 64-bit integer from a json.Number token.
func parseStrictInt64(raw any) (int64, error) {
	num, ok := raw.(json.Number)
	if !ok {
		return 0, errors.New("expected exact JSON integer")
	}
	n, err := strconv.ParseInt(num.String(), 10, 64)
	if err != nil {
		return 0, fmt.Errorf("invalid exact i64 '%s': %w", num.String(), err)
	}
	return n, nil
}

// parseStrictUint64 parses an exact unsigned 64-bit integer from a json.Number token.
func parseStrictUint64(raw any) (uint64, error) {
	num, ok := raw.(json.Number)
	if !ok {
		return 0, errors.New("expected exact non-negative JSON integer")
	}
	n, err := strconv.ParseUint(num.String(), 10, 64)
	if err != nil {
		return 0, fmt.Errorf("invalid exact u64 '%s': %w", num.String(), err)
	}
	return n, nil
}

// parseStrictFloat64 parses a finite float64 from a json.Number token.
func parseStrictFloat64(raw any) (float64, error) {
	num, ok := raw.(json.Number)
	if !ok {
		return 0, errors.New("expected JSON number")
	}
	f, err := strconv.ParseFloat(num.String(), 64)
	if err != nil || math.IsNaN(f) || math.IsInf(f, 0) {
		return 0, errors.New("expected finite JSON number")
	}
	return f, nil
}

// splitWireNameGo validates and splits a wire RPC/event name into (namespace, name).
func splitWireNameGo(wireName string) (string, string, error) {
	if wireName == "" || strings.HasPrefix(wireName, "rpc.") || strings.HasPrefix(wireName, "$/") {
		return "", "", fmt.Errorf("vivarium: invalid or reserved wire name '%s'", wireName)
	}
	parts := strings.Split(wireName, ".")
	switch len(parts) {
	case 1:
		return "", parts[0], nil
	case 2:
		if parts[0] == "" || parts[1] == "" {
			return "", "", fmt.Errorf("vivarium: invalid wire name '%s'", wireName)
		}
		return parts[0], parts[1], nil
	default:
		return "", "", fmt.Errorf("vivarium: wire name '%s' must be 'name' or 'namespace.name'", wireName)
	}
}

// toPascalCaseGo converts snake_case/kebab-case identifiers into PascalCase.
func toPascalCaseGo(s string) string {
	var b strings.Builder
	upperNext := true
	for _, r := range s {
		if r == '_' || r == '-' || r == '.' {
			upperNext = true
			continue
		}
		if upperNext {
			b.WriteRune(unicode.ToUpper(r))
			upperNext = false
		} else {
			b.WriteRune(r)
		}
	}
	return b.String()
}

// toSnakeCaseGo converts PascalCase/camelCase Go field names into snake_case wire names.
func toSnakeCaseGo(s string) string {
	var b strings.Builder
	runes := []rune(s)
	for i, r := range runes {
		if unicode.IsUpper(r) {
			if i > 0 {
				prev := runes[i-1]
				if unicode.IsLower(prev) || unicode.IsDigit(prev) ||
					(i+1 < len(runes) && unicode.IsLower(runes[i+1])) {
					b.WriteByte('_')
				}
			}
			b.WriteRune(unicode.ToLower(r))
		} else {
			b.WriteRune(r)
		}
	}
	return b.String()
}

// decodeBlobRefStrict validates every required BlobRef field and type so malformed wire objects
// return -32602 InvalidParams instead of silently yielding zero-value descriptors.
func decodeBlobRefStrict(raw any) (reflect.Value, error) {
	obj, ok := raw.(map[string]any)
	if !ok {
		return reflect.Value{}, errors.New("expected JSON object for BlobRef")
	}
	reqStr := func(key string) (string, error) {
		v, exists := obj[key]
		if !exists {
			return "", fmt.Errorf("BlobRef.%s is required", key)
		}
		s, ok := v.(string)
		if !ok {
			return "", fmt.Errorf("BlobRef.%s must be a string", key)
		}
		return s, nil
	}
	reqInt := func(key string) (int64, error) {
		v, exists := obj[key]
		if !exists {
			return 0, fmt.Errorf("BlobRef.%s is required", key)
		}
		n, err := parseStrictInt64(v)
		if err != nil {
			return 0, fmt.Errorf("BlobRef.%s: %w", key, err)
		}
		return n, nil
	}
	leaseID, err := reqStr("leaseId")
	if err != nil {
		return reflect.Value{}, err
	}
	mapKind, err := reqStr("mapKind")
	if err != nil {
		return reflect.Value{}, err
	}
	mapPath, err := reqStr("mapPath")
	if err != nil {
		return reflect.Value{}, err
	}
	offsetBytes, err := reqInt("offsetBytes")
	if err != nil {
		return reflect.Value{}, err
	}
	byteLength, err := reqInt("byteLength")
	if err != nil {
		return reflect.Value{}, err
	}
	roRaw, exists := obj["readOnly"]
	if !exists {
		return reflect.Value{}, errors.New("BlobRef.readOnly is required")
	}
	readOnly, ok := roRaw.(bool)
	if !ok {
		return reflect.Value{}, errors.New("BlobRef.readOnly must be a boolean")
	}
	var sessionOwned bool
	if soRaw, hasSO := obj["sessionOwned"]; hasSO && soRaw != nil {
		so, ok := soRaw.(bool)
		if !ok {
			return reflect.Value{}, errors.New("BlobRef.sessionOwned must be a boolean")
		}
		sessionOwned = so
	}
	return reflect.ValueOf(BlobRef{
		LeaseID:      leaseID,
		MapKind:      mapKind,
		MapPath:      mapPath,
		OffsetBytes:  offsetBytes,
		ByteLength:   byteLength,
		ReadOnly:     readOnly,
		SessionOwned: sessionOwned,
	}), nil
}

// decodeTensorRefStrict validates TensorRef shape, dtype, strides, and nested BlobRef strictly.
func decodeTensorRefStrict(raw any) (reflect.Value, error) {
	obj, ok := raw.(map[string]any)
	if !ok {
		return reflect.Value{}, errors.New("expected JSON object for TensorRef")
	}
	blobRaw, exists := obj["blob"]
	if !exists {
		return reflect.Value{}, errors.New("TensorRef.blob is required")
	}
	blobVal, err := decodeBlobRefStrict(blobRaw)
	if err != nil {
		return reflect.Value{}, err
	}
	dtypeRaw, exists := obj["dtype"]
	if !exists {
		return reflect.Value{}, errors.New("TensorRef.dtype is required")
	}
	dtype, ok := dtypeRaw.(string)
	if !ok {
		return reflect.Value{}, errors.New("TensorRef.dtype must be a string")
	}
	decodeIntSlice := func(key string) ([]int64, error) {
		v, has := obj[key]
		if !has {
			return nil, fmt.Errorf("TensorRef.%s is required", key)
		}
		arr, ok := v.([]any)
		if !ok {
			return nil, fmt.Errorf("TensorRef.%s must be an array", key)
		}
		out := make([]int64, len(arr))
		for i, item := range arr {
			n, err := parseStrictInt64(item)
			if err != nil {
				return nil, fmt.Errorf("TensorRef.%s[%d]: %w", key, i, err)
			}
			out[i] = n
		}
		return out, nil
	}
	shape, err := decodeIntSlice("shape")
	if err != nil {
		return reflect.Value{}, err
	}
	byteStrides, err := decodeIntSlice("byteStrides")
	if err != nil {
		return reflect.Value{}, err
	}
	return reflect.ValueOf(TensorRef{
		Blob:        blobVal.Interface().(BlobRef),
		Dtype:       dtype,
		Shape:       shape,
		ByteStrides: byteStrides,
	}), nil
}
