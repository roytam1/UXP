/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "builtin/Stream.h"

#include "js/Stream.h"

#include "jscntxt.h"

#include "gc/Heap.h"
#include "vm/GlobalObject.h"
#include "vm/SharedArrayObject.h"
#include "vm/SelfHosting.h"

#include "jsobjinlines.h"

#include "vm/NativeObject-inl.h"

#include "zlib.h"

using namespace js;

enum StreamSlots {
    StreamSlot_Controller,
    StreamSlot_Reader,
    StreamSlot_State,
    StreamSlot_StoredError,
    StreamSlotCount
};

enum ReaderSlots {
    ReaderSlot_Stream,
    ReaderSlot_Requests,
    ReaderSlot_ClosedPromise,
    ReaderSlotCount,
};

enum ReaderType {
    ReaderType_Default,
    ReaderType_BYOB
};

enum WritableStreamSlots {
    WritableStreamSlot_Controller,
    WritableStreamSlot_Writer,
    WritableStreamSlot_State,
    WritableStreamSlot_StoredError,
    WritableStreamSlot_WriteRequests,
    WritableStreamSlot_InFlightWriteRequest,
    WritableStreamSlot_CloseRequest,
    WritableStreamSlot_InFlightCloseRequest,
    WritableStreamSlot_PendingAbortRequest,
    WritableStreamSlot_Backpressure,
    WritableStreamSlotCount
};

enum WritableStreamState {
    WritableStream_Writable,
    WritableStream_Closed,
    WritableStream_Erroring,
    WritableStream_Errored
};

enum WritableWriterSlots {
    WritableWriterSlot_Stream,
    WritableWriterSlot_ClosedPromise,
    WritableWriterSlot_ReadyPromise,
    WritableWriterSlotCount
};

// ReadableStreamDefaultController and ReadableByteStreamController are both
// queue containers and must have these slots at identical offsets.
enum QueueContainerSlots {
    QueueContainerSlot_Queue,
    QueueContainerSlot_TotalSize,
    QueueContainerSlotCount
};

// These slots are identical between the two types of ReadableStream
// controllers.
enum ControllerSlots {
    ControllerSlot_Stream = QueueContainerSlotCount,
    ControllerSlot_UnderlyingSource,
    ControllerSlot_StrategyHWM,
    ControllerSlot_Flags,
    ControllerSlotCount
};

enum DefaultControllerSlots {
    DefaultControllerSlot_StrategySize = ControllerSlotCount,
    DefaultControllerSlotCount
};

enum ByteControllerSlots {
    ByteControllerSlot_BYOBRequest = ControllerSlotCount,
    ByteControllerSlot_PendingPullIntos,
    ByteControllerSlot_AutoAllocateSize,
    ByteControllerSlotCount
};

enum WritableControllerSlots {
    WritableControllerSlot_Stream = QueueContainerSlotCount,
    WritableControllerSlot_UnderlyingSink,
    WritableControllerSlot_StrategySize,
    WritableControllerSlot_StrategyHWM,
    WritableControllerSlot_Flags,
    WritableControllerSlotCount
};

enum WritableControllerFlags {
    WritableControllerFlag_Started = 1 << 0,
};

enum ControllerFlags {
    ControllerFlag_Started        = 1 << 0,
    ControllerFlag_Pulling        = 1 << 1,
    ControllerFlag_PullAgain      = 1 << 2,
    ControllerFlag_CloseRequested = 1 << 3,
    ControllerFlag_TeeBranch      = 1 << 4,
    ControllerFlag_TeeBranch1     = 1 << 5,
    ControllerFlag_TeeBranch2     = 1 << 6,
    ControllerFlag_ExternalSource = 1 << 7,
    ControllerFlag_SourceLocked   = 1 << 8,
};

// Offset at which embedding flags are stored.
constexpr uint8_t ControllerEmbeddingFlagsOffset = 24;

enum BYOBRequestSlots {
    BYOBRequestSlot_Controller,
    BYOBRequestSlot_View,
    BYOBRequestSlotCount
};

template<class T>
MOZ_ALWAYS_INLINE bool
Is(const HandleValue v)
{
    return v.isObject() && v.toObject().is<T>();
}

// WebIDL dictionaries treat a null argument like an empty dictionary.
MOZ_ALWAYS_INLINE bool
IsDictionaryArg(HandleValue v)
{
    return !v.isUndefined() && !v.isNull();
}

static bool
IsAbortSignal(HandleValue v)
{
    if (!v.isObject())
        return false;
    const Class* clasp = v.toObject().getClass();
    return clasp->name && strcmp(clasp->name, "AbortSignal") == 0;
}

#ifdef DEBUG
static bool
IsReadableStreamController(const JSObject* controller)
{
    return controller->is<ReadableStreamDefaultController>() ||
           controller->is<ReadableByteStreamController>();
}

static bool
IsQueueContainer(const JSObject* container)
{
    return IsReadableStreamController(container) ||
           container->is<WritableStreamDefaultController>();
}
#endif // DEBUG

static inline uint32_t
ControllerFlags(const NativeObject* controller)
{
    MOZ_ASSERT(IsReadableStreamController(controller));
    return controller->getFixedSlot(ControllerSlot_Flags).toInt32();
}

static inline void
AddControllerFlags(NativeObject* controller, uint32_t flags)
{
    MOZ_ASSERT(IsReadableStreamController(controller));
    controller->setFixedSlot(ControllerSlot_Flags,
                             Int32Value(ControllerFlags(controller) | flags));
}

static inline void
RemoveControllerFlags(NativeObject* controller, uint32_t flags)
{
    MOZ_ASSERT(IsReadableStreamController(controller));
    controller->setFixedSlot(ControllerSlot_Flags,
                             Int32Value(ControllerFlags(controller) & ~flags));
}

static inline uint32_t
StreamState(const ReadableStream* stream)
{
    return stream->getFixedSlot(StreamSlot_State).toInt32();
}

static inline void
SetStreamState(ReadableStream* stream, uint32_t state)
{
    MOZ_ASSERT_IF(stream->disturbed(), state & ReadableStream::Disturbed);
    MOZ_ASSERT_IF(stream->closed() || stream->errored(), !(state & ReadableStream::Readable));
    stream->setFixedSlot(StreamSlot_State, Int32Value(state));
}

bool
ReadableStream::readable() const
{
    return StreamState(this) & Readable;
}

bool
ReadableStream::closed() const
{
    return StreamState(this) & Closed;
}

bool
ReadableStream::errored() const
{
    return StreamState(this) & Errored;
}

bool
ReadableStream::disturbed() const
{
    return StreamState(this) & Disturbed;
}

static inline WritableStreamState
WritableState(const WritableStream* stream)
{
    return static_cast<WritableStreamState>(stream->getFixedSlot(WritableStreamSlot_State).toInt32());
}

static inline void
SetWritableState(WritableStream* stream, WritableStreamState state)
{
    stream->setFixedSlot(WritableStreamSlot_State, Int32Value(state));
}

bool
WritableStream::writable() const
{
    return WritableState(this) == WritableStream_Writable;
}

bool
WritableStream::closed() const
{
    return WritableState(this) == WritableStream_Closed;
}

bool
WritableStream::erroring() const
{
    return WritableState(this) == WritableStream_Erroring;
}

bool
WritableStream::errored() const
{
    return WritableState(this) == WritableStream_Errored;
}

inline static bool
ReaderHasStream(const NativeObject* reader)
{
    MOZ_ASSERT(JS::IsReadableStreamReader(reader));
    return !reader->getFixedSlot(ReaderSlot_Stream).isUndefined();
}

bool
js::ReadableStreamReaderIsClosed(const JSObject* reader)
{
    return !ReaderHasStream(&reader->as<NativeObject>());
}

inline static MOZ_MUST_USE ReadableStream*
StreamFromController(const NativeObject* controller)
{
    MOZ_ASSERT(IsReadableStreamController(controller));
    return &controller->getFixedSlot(ControllerSlot_Stream).toObject().as<ReadableStream>();
}

inline static MOZ_MUST_USE NativeObject*
ControllerFromStream(const ReadableStream* stream)
{
    Value controllerVal = stream->getFixedSlot(StreamSlot_Controller);
    MOZ_ASSERT(IsReadableStreamController(&controllerVal.toObject()));
    return &controllerVal.toObject().as<NativeObject>();
}

inline static bool
HasController(const ReadableStream* stream)
{
    return !stream->getFixedSlot(StreamSlot_Controller).isUndefined();
}

JS::ReadableStreamMode
ReadableStream::mode() const
{
    NativeObject* controller = ControllerFromStream(this);
    if (controller->is<ReadableStreamDefaultController>())
        return JS::ReadableStreamMode::Default;
    return controller->as<ReadableByteStreamController>().hasExternalSource()
           ? JS::ReadableStreamMode::ExternalSource
           : JS::ReadableStreamMode::Byte;
}

inline static MOZ_MUST_USE ReadableStream*
StreamFromReader(const NativeObject* reader)
{
    MOZ_ASSERT(ReaderHasStream(reader));
    return &reader->getFixedSlot(ReaderSlot_Stream).toObject().as<ReadableStream>();
}

inline static MOZ_MUST_USE NativeObject*
ReaderFromStream(const NativeObject* stream)
{
    Value readerVal = stream->getFixedSlot(StreamSlot_Reader);
    MOZ_ASSERT(JS::IsReadableStreamReader(&readerVal.toObject()));
    return &readerVal.toObject().as<NativeObject>();
}

inline static bool
HasReader(const ReadableStream* stream)
{
    return !stream->getFixedSlot(StreamSlot_Reader).isUndefined();
}

inline static MOZ_MUST_USE WritableStream*
StreamFromWriter(const NativeObject* writer)
{
    return &writer->getFixedSlot(WritableWriterSlot_Stream).toObject().as<WritableStream>();
}

inline static MOZ_MUST_USE WritableStreamDefaultController*
WritableControllerFromStream(const WritableStream* stream)
{
    Value controllerVal = stream->getFixedSlot(WritableStreamSlot_Controller);
    return &controllerVal.toObject().as<WritableStreamDefaultController>();
}

inline static bool
HasWriter(const WritableStream* stream)
{
    return !stream->getFixedSlot(WritableStreamSlot_Writer).isUndefined();
}

bool
WritableStream::locked() const
{
    return HasWriter(this);
}

static inline uint32_t
WritableControllerFlags(const WritableStreamDefaultController* controller)
{
    return controller->getFixedSlot(WritableControllerSlot_Flags).toInt32();
}

static inline void
AddWritableControllerFlags(WritableStreamDefaultController* controller, uint32_t flags)
{
    controller->setFixedSlot(WritableControllerSlot_Flags,
                             Int32Value(WritableControllerFlags(controller) | flags));
}

inline static MOZ_MUST_USE JSFunction*
NewHandler(JSContext *cx, Native handler, HandleObject target)
{
    RootedAtom funName(cx, cx->names().empty);
    RootedFunction handlerFun(cx, NewNativeFunction(cx, handler, 0, funName,
                                                    gc::AllocKind::FUNCTION_EXTENDED,
                                                    GenericObject));
    if (!handlerFun)
        return nullptr;
    handlerFun->setExtendedSlot(0, ObjectValue(*target));
    return handlerFun;
}

template<class T>
inline static MOZ_MUST_USE T*
TargetFromHandler(JSObject& handler)
{
    return &handler.as<JSFunction>().getExtendedSlot(0).toObject().as<T>();
}

inline static MOZ_MUST_USE bool
ResetQueue(JSContext* cx, HandleNativeObject container);

inline static MOZ_MUST_USE bool
DequeueValue(JSContext* cx, HandleNativeObject container, MutableHandleValue chunk);

MOZ_MUST_USE static bool
EnqueueValueWithSize(JSContext* cx, HandleNativeObject container, HandleValue value,
                     HandleValue sizeVal);

MOZ_MUST_USE static bool
ValidateAndNormalizeQueuingStrategy(JSContext* cx, HandleValue size,
                                    HandleValue highWaterMarkVal, double* highWaterMark);

inline static MOZ_MUST_USE bool
InvokeOrNoop(JSContext* cx, HandleValue O, HandlePropertyName P, HandleValue arg,
             MutableHandleValue rval);

static MOZ_MUST_USE JSObject*
PromiseInvokeOrNoop(JSContext* cx, HandleValue O, HandlePropertyName P, HandleValue arg);

static MOZ_MUST_USE JSObject*
PromiseRejectedWithPendingError(JSContext* cx) {
    // Not much we can do about uncatchable exceptions, just bail.
    RootedValue exn(cx);
    if (!GetAndClearException(cx, &exn))
        return nullptr;
    return PromiseObject::unforgeableReject(cx, exn);
}

static bool
ReportArgTypeError(JSContext* cx, const char* funName, const char* expectedType,
                   HandleValue arg)
{
    UniqueChars bytes = DecompileValueGenerator(cx, JSDVG_SEARCH_STACK, arg, nullptr);
    if (!bytes)
        return false;

    return JS_ReportErrorFlagsAndNumberLatin1(cx, JSREPORT_ERROR, GetErrorMessage,
                                              nullptr, JSMSG_NOT_EXPECTED_TYPE,
                                              funName, expectedType, bytes.get());
}

static MOZ_MUST_USE bool
ReturnPromiseRejectedWithPendingError(JSContext* cx, const CallArgs& args)
{
    JSObject* promise = PromiseRejectedWithPendingError(cx);
    if (!promise)
        return false;

    args.rval().setObject(*promise);
    return true;
}

static MOZ_MUST_USE bool
RejectNonGenericMethod(JSContext* cx, const CallArgs& args,
                       const char* className, const char* methodName)
{
    ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                      nullptr, className, methodName);

    return ReturnPromiseRejectedWithPendingError(cx, args);
}

static bool
ReadableStreamAsyncIterator_next(JSContext* cx, unsigned argc, Value* vp);

static bool
ReadableStreamAsyncIterator_return(JSContext* cx, unsigned argc, Value* vp);

inline static MOZ_MUST_USE NativeObject*
SetNewList(JSContext* cx, HandleNativeObject container, uint32_t slot)
{
    NativeObject* list = NewObjectWithNullTaggedProto<PlainObject>(cx);
    if (!list)
        return nullptr;
    container->setFixedSlot(slot, ObjectValue(*list));
    return list;
}

inline static MOZ_MUST_USE bool
AppendToList(JSContext* cx, HandleNativeObject list, HandleValue value)
{
    uint32_t length = list->getDenseInitializedLength();

    if (!list->ensureElements(cx, length + 1))
        return false;

    list->ensureDenseInitializedLength(cx, length, 1);
    list->setDenseElement(length, value);

    return true;
}

template<class T>
inline static MOZ_MUST_USE T*
PeekList(NativeObject* list)
{
    MOZ_ASSERT(list->getDenseInitializedLength() > 0);
    return &list->getDenseElement(0).toObject().as<T>();
}

template<class T>
inline static MOZ_MUST_USE T*
ShiftFromList(JSContext* cx, HandleNativeObject list)
{
    uint32_t length = list->getDenseInitializedLength();
    MOZ_ASSERT(length > 0);

    Rooted<T*> entry(cx, &list->getDenseElement(0).toObject().as<T>());
    list->moveDenseElements(0, 1, length - 1);

    list->setDenseInitializedLength(length - 1);
    list->shrinkElements(cx, length - 1);

    return entry;
}

class ByteStreamChunk : public NativeObject
{
  private:
    enum Slots {
        Slot_Buffer = 0,
        Slot_ByteOffset,
        Slot_ByteLength,
        SlotCount
    };

  public:
    static const Class class_;

    ArrayBufferObject* buffer() {
        return &getFixedSlot(Slot_Buffer).toObject().as<ArrayBufferObject>();
    }
    uint32_t byteOffset() { return getFixedSlot(Slot_ByteOffset).toInt32(); }
    void SetByteOffset(uint32_t offset) {
        setFixedSlot(Slot_ByteOffset, Int32Value(offset));
    }
    uint32_t byteLength() { return getFixedSlot(Slot_ByteLength).toInt32(); }
    void SetByteLength(uint32_t length) {
        setFixedSlot(Slot_ByteLength, Int32Value(length));
    }

    static ByteStreamChunk* create(JSContext* cx, HandleObject buffer, uint32_t byteOffset,
                                   uint32_t byteLength)
   {
        Rooted<ByteStreamChunk*> chunk(cx, NewObjectWithClassProto<ByteStreamChunk>(cx));
        if (!chunk)
            return nullptr;

        chunk->setFixedSlot(Slot_Buffer, ObjectValue(*buffer));
        chunk->setFixedSlot(Slot_ByteOffset, Int32Value(byteOffset));
        chunk->setFixedSlot(Slot_ByteLength, Int32Value(byteLength));
        return chunk;
   }
};

const Class ByteStreamChunk::class_ = {
    "ByteStreamChunk",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

class PullIntoDescriptor : public NativeObject
{
  private:
    enum Slots {
        Slot_buffer,
        Slot_ByteOffset,
        Slot_ByteLength,
        Slot_BytesFilled,
        Slot_ElementSize,
        Slot_Ctor,
        Slot_ReaderType,
        SlotCount
    };
  public:
    static const Class class_;

    ArrayBufferObject* buffer() {
        return &getFixedSlot(Slot_buffer).toObject().as<ArrayBufferObject>();
    }
    void setBuffer(ArrayBufferObject* buffer) { setFixedSlot(Slot_buffer, ObjectValue(*buffer)); }
    JSObject* ctor() { return getFixedSlot(Slot_Ctor).toObjectOrNull(); }
    uint32_t byteOffset() const { return getFixedSlot(Slot_ByteOffset).toInt32(); }
    uint32_t byteLength() const { return getFixedSlot(Slot_ByteLength).toInt32(); }
    uint32_t bytesFilled() const { return getFixedSlot(Slot_BytesFilled).toInt32(); }
    void setBytesFilled(int32_t bytes) { setFixedSlot(Slot_BytesFilled, Int32Value(bytes)); }
    uint32_t elementSize() const { return getFixedSlot(Slot_ElementSize).toInt32(); }
    uint32_t readerType() const { return getFixedSlot(Slot_ReaderType).toInt32(); }

    static PullIntoDescriptor* create(JSContext* cx, HandleArrayBufferObject buffer,
                                      uint32_t byteOffset, uint32_t byteLength,
                                      uint32_t bytesFilled, uint32_t elementSize,
                                      HandleObject ctor, uint32_t readerType)
   {
        Rooted<PullIntoDescriptor*> descriptor(cx, NewObjectWithClassProto<PullIntoDescriptor>(cx));
        if (!descriptor)
            return nullptr;

        descriptor->setFixedSlot(Slot_buffer, ObjectValue(*buffer));
        descriptor->setFixedSlot(Slot_Ctor, ObjectOrNullValue(ctor));
        descriptor->setFixedSlot(Slot_ByteOffset, Int32Value(byteOffset));
        descriptor->setFixedSlot(Slot_ByteLength, Int32Value(byteLength));
        descriptor->setFixedSlot(Slot_BytesFilled, Int32Value(bytesFilled));
        descriptor->setFixedSlot(Slot_ElementSize, Int32Value(elementSize));
        descriptor->setFixedSlot(Slot_ReaderType, Int32Value(readerType));
        return descriptor;
   }
};

const Class PullIntoDescriptor::class_ = {
    "PullIntoDescriptor",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

class QueueEntry : public NativeObject
{
  private:
    enum Slots {
        Slot_Value = 0,
        Slot_Size,
        SlotCount
    };

  public:
    static const Class class_;

    Value value() { return getFixedSlot(Slot_Value); }
    double size() { return getFixedSlot(Slot_Size).toNumber(); }

    static QueueEntry* create(JSContext* cx, HandleValue value, double size)
   {
        Rooted<QueueEntry*> entry(cx, NewObjectWithClassProto<QueueEntry>(cx));
        if (!entry)
            return nullptr;

        entry->setFixedSlot(Slot_Value, value);
        entry->setFixedSlot(Slot_Size, NumberValue(size));

        return entry;
   }
};

const Class QueueEntry::class_ = {
    "QueueEntry",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

class WritableStreamWriteRecord : public NativeObject
{
  private:
    enum Slots {
        Slot_Chunk = 0,
        SlotCount
    };

  public:
    static const Class class_;

    Value chunk() { return getFixedSlot(Slot_Chunk); }

    static WritableStreamWriteRecord* create(JSContext* cx, HandleValue chunk)
    {
        Rooted<WritableStreamWriteRecord*> record(cx);
        record = NewObjectWithClassProto<WritableStreamWriteRecord>(cx);
        if (!record)
            return nullptr;

        record->setFixedSlot(Slot_Chunk, chunk);
        return record;
    }
};

const Class WritableStreamWriteRecord::class_ = {
    "WritableStreamWriteRecord",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

class WritableStreamPendingAbortRequest : public NativeObject
{
  private:
    enum Slots {
        Slot_Stream = 0,
        Slot_Promise,
        Slot_Reason,
        Slot_WasAlreadyErroring,
        SlotCount
    };

  public:
    static const Class class_;

    WritableStream* stream() {
        return &getFixedSlot(Slot_Stream).toObject().as<WritableStream>();
    }
    PromiseObject* promise() {
        return &getFixedSlot(Slot_Promise).toObject().as<PromiseObject>();
    }
    Value reason() { return getFixedSlot(Slot_Reason); }
    bool wasAlreadyErroring() { return getFixedSlot(Slot_WasAlreadyErroring).toBoolean(); }

    static WritableStreamPendingAbortRequest* create(JSContext* cx,
                                                     Handle<WritableStream*> stream,
                                                     Handle<PromiseObject*> promise,
                                                     HandleValue reason,
                                                     bool wasAlreadyErroring)
    {
        Rooted<WritableStreamPendingAbortRequest*> request(cx);
        request = NewObjectWithClassProto<WritableStreamPendingAbortRequest>(cx);
        if (!request)
            return nullptr;

        request->setFixedSlot(Slot_Stream, ObjectValue(*stream));
        request->setFixedSlot(Slot_Promise, ObjectValue(*promise));
        request->setFixedSlot(Slot_Reason, reason);
        request->setFixedSlot(Slot_WasAlreadyErroring, BooleanValue(wasAlreadyErroring));
        return request;
    }
};

const Class WritableStreamPendingAbortRequest::class_ = {
    "WritableStreamPendingAbortRequest",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

class TeeState : public NativeObject
{
  private:
    enum Slots {
        Slot_Flags = 0,
        Slot_Reason1,
        Slot_Reason2,
        Slot_Promise,
        Slot_Stream,
        Slot_Branch1,
        Slot_Branch2,
        SlotCount
    };

    enum Flags
    {
        Flag_ClosedOrErrored = 1 << 0,
        Flag_Canceled1 =       1 << 1,
        Flag_Canceled2 =       1 << 2,
        Flag_CloneForBranch2 = 1 << 3,
    };
    uint32_t flags() const { return getFixedSlot(Slot_Flags).toInt32(); }
    void setFlags(uint32_t flags) { setFixedSlot(Slot_Flags, Int32Value(flags)); }

  public:
    static const Class class_;

    bool cloneForBranch2() const { return flags() & Flag_CloneForBranch2; }

    bool closedOrErrored() const { return flags() & Flag_ClosedOrErrored; }
    void setClosedOrErrored() {
        MOZ_ASSERT(!(flags() & Flag_ClosedOrErrored));
        setFlags(flags() | Flag_ClosedOrErrored);
    }

    bool canceled1() const { return flags() & Flag_Canceled1; }
    void setCanceled1(HandleValue reason) {
        MOZ_ASSERT(!(flags() & Flag_Canceled1));
        setFlags(flags() | Flag_Canceled1);
        setFixedSlot(Slot_Reason1, reason);
    }

    bool canceled2() const { return flags() & Flag_Canceled2; }
    void setCanceled2(HandleValue reason) {
        MOZ_ASSERT(!(flags() & Flag_Canceled2));
        setFlags(flags() | Flag_Canceled2);
        setFixedSlot(Slot_Reason2, reason);
    }

    Value reason1() const {
        MOZ_ASSERT(canceled1());
        return getFixedSlot(Slot_Reason1);
    }

    Value reason2() const {
        MOZ_ASSERT(canceled2());
        return getFixedSlot(Slot_Reason2);
    }

    PromiseObject* promise() {
        return &getFixedSlot(Slot_Promise).toObject().as<PromiseObject>();
    }
    ReadableStream* stream() {
        return &getFixedSlot(Slot_Stream).toObject().as<ReadableStream>();
    }
    ReadableStreamDefaultReader* reader() {
        return &ReaderFromStream(stream())->as<ReadableStreamDefaultReader>();
    }

    ReadableStreamDefaultController* branch1() {
        ReadableStreamDefaultController* controller = &getFixedSlot(Slot_Branch1).toObject()
                                                       .as<ReadableStreamDefaultController>();
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch);
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch1);
        return controller;
    }
    void setBranch1(ReadableStreamDefaultController* controller) {
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch);
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch1);
        setFixedSlot(Slot_Branch1, ObjectValue(*controller));
    }

    ReadableStreamDefaultController* branch2() {
        ReadableStreamDefaultController* controller = &getFixedSlot(Slot_Branch2).toObject()
                                                       .as<ReadableStreamDefaultController>();
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch);
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch2);
        return controller;
    }
    void setBranch2(ReadableStreamDefaultController* controller) {
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch);
        MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_TeeBranch2);
        setFixedSlot(Slot_Branch2, ObjectValue(*controller));
    }

    static TeeState* create(JSContext* cx, Handle<ReadableStream*> stream) {
        Rooted<TeeState*> state(cx, NewObjectWithClassProto<TeeState>(cx));
        if (!state)
            return nullptr;

        Rooted<PromiseObject*> promise(cx, PromiseObject::createSkippingExecutor(cx));
        if (!promise)
            return nullptr;

        state->setFixedSlot(Slot_Flags, Int32Value(0));
        state->setFixedSlot(Slot_Promise, ObjectValue(*promise));
        state->setFixedSlot(Slot_Stream, ObjectValue(*stream));

        return state;
   }
};

const Class TeeState::class_ = {
    "TeeState",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

class ReadableStreamAsyncIterator : public NativeObject
{
  private:
    enum Slots {
        Slot_Reader = 0,
        Slot_PreventCancel,
        Slot_Done,
        Slot_OngoingPromise,
        SlotCount
    };

  public:
    static const Class class_;

    bool hasReader() const { return !getFixedSlot(Slot_Reader).isUndefined(); }
    ReadableStreamDefaultReader* reader() {
        return &getFixedSlot(Slot_Reader).toObject().as<ReadableStreamDefaultReader>();
    }
    void clearReader() { setFixedSlot(Slot_Reader, UndefinedValue()); }

    bool preventCancel() const { return getFixedSlot(Slot_PreventCancel).toBoolean(); }
    bool done() const { return getFixedSlot(Slot_Done).toBoolean(); }
    void setDone() { setFixedSlot(Slot_Done, BooleanValue(true)); }

    PromiseObject* ongoingPromise() {
        return &getFixedSlot(Slot_OngoingPromise).toObject().as<PromiseObject>();
    }
    bool hasPendingOperation() {
        if (getFixedSlot(Slot_OngoingPromise).isUndefined())
            return false;

        PromiseObject* promise = ongoingPromise();
        if (promise->state() == JS::PromiseState::Pending)
            return true;

        setFixedSlot(Slot_OngoingPromise, UndefinedValue());
        return false;
    }
    void setOngoingPromise(HandleObject promise) {
        MOZ_ASSERT(promise->is<PromiseObject>());
        setFixedSlot(Slot_OngoingPromise, ObjectValue(*promise));
    }

    static ReadableStreamAsyncIterator*
    create(JSContext* cx, Handle<ReadableStreamDefaultReader*> reader, bool preventCancel)
    {
        RootedObject proto(cx);
        proto = GlobalObject::getOrCreateReadableStreamAsyncIteratorPrototype(cx, cx->global());
        if (!proto)
            return nullptr;

        RootedObject obj(cx, NewNativeObjectWithGivenProto(cx, &class_, proto));
        if (!obj)
            return nullptr;

        Handle<ReadableStreamAsyncIterator*> iterator = obj.as<ReadableStreamAsyncIterator>();
        iterator->setFixedSlot(Slot_Reader, ObjectValue(*reader));
        iterator->setFixedSlot(Slot_PreventCancel, BooleanValue(preventCancel));
        iterator->setFixedSlot(Slot_Done, BooleanValue(false));
        iterator->setFixedSlot(Slot_OngoingPromise, UndefinedValue());
        return iterator;
    }
};

const Class ReadableStreamAsyncIterator::class_ = {
    "ReadableStreamAsyncIterator",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

class ReadableStreamAsyncIteratorRequest : public NativeObject
{
  public:
    enum Kind {
        Kind_Next,
        Kind_Return
    };

  private:
    enum Slots {
        Slot_Iterator = 0,
        Slot_Kind,
        Slot_Value,
        SlotCount
    };

  public:
    static const Class class_;

    ReadableStreamAsyncIterator* iterator() {
        return &getFixedSlot(Slot_Iterator).toObject().as<ReadableStreamAsyncIterator>();
    }
    Kind kind() const { return static_cast<Kind>(getFixedSlot(Slot_Kind).toInt32()); }
    Value value() const { return getFixedSlot(Slot_Value); }

    static ReadableStreamAsyncIteratorRequest*
    create(JSContext* cx, Handle<ReadableStreamAsyncIterator*> iterator, Kind kind,
           HandleValue value)
    {
        Rooted<ReadableStreamAsyncIteratorRequest*> request(cx);
        request = NewObjectWithClassProto<ReadableStreamAsyncIteratorRequest>(cx);
        if (!request)
            return nullptr;

        request->setFixedSlot(Slot_Iterator, ObjectValue(*iterator));
        request->setFixedSlot(Slot_Kind, Int32Value(kind));
        request->setFixedSlot(Slot_Value, value);
        return request;
    }
};

const Class ReadableStreamAsyncIteratorRequest::class_ = {
    "ReadableStreamAsyncIteratorRequest",
    JSCLASS_HAS_RESERVED_SLOTS(SlotCount)
};

static const JSFunctionSpec ReadableStreamAsyncIterator_methods[] = {
    JS_FN("next",   ReadableStreamAsyncIterator_next,   0, JSPROP_ENUMERATE),
    JS_FN("return", ReadableStreamAsyncIterator_return, 1, JSPROP_ENUMERATE),
    JS_FS_END
};

/* static */ NativeObject*
GlobalObject::getOrCreateReadableStreamAsyncIteratorPrototype(JSContext* cx,
                                                              Handle<GlobalObject*> global)
{
    Value protoVal = global->getReservedSlot(READABLE_STREAM_ASYNC_ITERATOR_PROTO);
    if (protoVal.isObject())
        return &protoVal.toObject().as<NativeObject>();

    RootedObject asyncIteratorProto(cx, getOrCreateAsyncIteratorPrototype(cx, global));
    if (!asyncIteratorProto)
        return nullptr;

    RootedNativeObject proto(cx);
    proto = createBlankPrototypeInheriting(cx, global, &PlainObject::class_, asyncIteratorProto);
    if (!proto)
        return nullptr;

    if (!DefinePropertiesAndFunctions(cx, proto, nullptr, ReadableStreamAsyncIterator_methods))
        return nullptr;

    global->setReservedSlot(READABLE_STREAM_ASYNC_ITERATOR_PROTO, ObjectValue(*proto));
    return proto;
}

class PipeToState : public NativeObject
{
  public:
    enum Slots {
        Slot_Flags = 0,
        Slot_Source,
        Slot_Dest,
        Slot_Reader,
        Slot_Writer,
        Slot_Promise,
        Slot_StoredError,
        Slot_Signal,
        Slot_AbortAlgorithm,
        Slot_PendingAction,
        Slot_PendingWrites,
        Slot_PendingChunk,
        SlotCount
    };

  private:
    enum Flags {
        Flag_PreventClose = 1 << 0,
        Flag_PreventAbort = 1 << 1,
        Flag_PreventCancel = 1 << 2,
        Flag_ShuttingDown = 1 << 3,
        Flag_Reading = 1 << 4,
        Flag_HasError = 1 << 5,
        Flag_HasPendingChunk = 1 << 6,
    };

  public:
    enum PendingAction {
        Action_None,
        Action_AbortDest,
        Action_CancelSource,
        Action_CloseDest,
        Action_Finalize
    };

    static const Class class_;

    uint32_t flags() const { return getFixedSlot(Slot_Flags).toInt32(); }
    void setFlags(uint32_t flags) { setFixedSlot(Slot_Flags, Int32Value(flags)); }
    bool preventClose() const { return flags() & Flag_PreventClose; }
    bool preventAbort() const { return flags() & Flag_PreventAbort; }
    bool preventCancel() const { return flags() & Flag_PreventCancel; }
    bool shuttingDown() const { return flags() & Flag_ShuttingDown; }
    bool reading() const { return flags() & Flag_Reading; }
    bool hasError() const { return flags() & Flag_HasError; }
    void setShuttingDown() { setFlags(flags() | Flag_ShuttingDown); }
    void setReading() { setFlags(flags() | Flag_Reading); }
    void clearReading() { setFlags(flags() & ~Flag_Reading); }
    bool hasPendingChunk() const { return flags() & Flag_HasPendingChunk; }
    void setHasPendingChunk() { setFlags(flags() | Flag_HasPendingChunk); }
    void clearHasPendingChunk() { setFlags(flags() & ~Flag_HasPendingChunk); }
    Value pendingChunk() const { return getFixedSlot(Slot_PendingChunk); }
    void setPendingChunk(HandleValue chunk) { setFixedSlot(Slot_PendingChunk, chunk); }
    void setError(HandleValue error) {
        setFixedSlot(Slot_StoredError, error);
        setFlags(flags() | Flag_HasError);
    }

    ReadableStream* source() {
        return &getFixedSlot(Slot_Source).toObject().as<ReadableStream>();
    }
    WritableStream* dest() {
        return &getFixedSlot(Slot_Dest).toObject().as<WritableStream>();
    }
    ReadableStreamDefaultReader* reader() {
        return &getFixedSlot(Slot_Reader).toObject().as<ReadableStreamDefaultReader>();
    }
    WritableStreamDefaultWriter* writer() {
        return &getFixedSlot(Slot_Writer).toObject().as<WritableStreamDefaultWriter>();
    }
    PromiseObject* promise() {
        return &getFixedSlot(Slot_Promise).toObject().as<PromiseObject>();
    }
    Value storedError() const { return getFixedSlot(Slot_StoredError); }
    Value signal() const { return getFixedSlot(Slot_Signal); }
    Value abortAlgorithm() const { return getFixedSlot(Slot_AbortAlgorithm); }
    void setAbortAlgorithm(HandleObject handler) {
        setFixedSlot(Slot_AbortAlgorithm, ObjectValue(*handler));
    }
    PendingAction pendingAction() const {
        return static_cast<PendingAction>(getFixedSlot(Slot_PendingAction).toInt32());
    }
    void setPendingAction(PendingAction action) {
        setFixedSlot(Slot_PendingAction, Int32Value(action));
    }
    uint32_t pendingWrites() const {
        return getFixedSlot(Slot_PendingWrites).toInt32();
    }
    void addPendingWrite() {
        setFixedSlot(Slot_PendingWrites, Int32Value(pendingWrites() + 1));
    }
    void finishPendingWrite() {
        MOZ_ASSERT(pendingWrites() > 0);
        setFixedSlot(Slot_PendingWrites, Int32Value(pendingWrites() - 1));
    }

    static PipeToState* create(JSContext* cx, Handle<ReadableStream*> source,
                               Handle<WritableStream*> dest, HandleObject reader,
                               HandleObject writer, bool preventClose,
                               bool preventAbort, bool preventCancel,
                               HandleValue signal)
    {
        Rooted<PipeToState*> state(cx, NewObjectWithClassProto<PipeToState>(cx));
        if (!state)
            return nullptr;

        Rooted<PromiseObject*> promise(cx, PromiseObject::createSkippingExecutor(cx));
        if (!promise)
            return nullptr;

        uint32_t flags = 0;
        if (preventClose)
            flags |= Flag_PreventClose;
        if (preventAbort)
            flags |= Flag_PreventAbort;
        if (preventCancel)
            flags |= Flag_PreventCancel;

        state->setFixedSlot(Slot_Flags, Int32Value(flags));
        state->setFixedSlot(Slot_Source, ObjectValue(*source));
        state->setFixedSlot(Slot_Dest, ObjectValue(*dest));
        state->setFixedSlot(Slot_Reader, ObjectValue(*reader));
        state->setFixedSlot(Slot_Writer, ObjectValue(*writer));
        state->setFixedSlot(Slot_Promise, ObjectValue(*promise));
        state->setFixedSlot(Slot_StoredError, UndefinedValue());
        state->setFixedSlot(Slot_Signal, signal);
        state->setFixedSlot(Slot_AbortAlgorithm, UndefinedValue());
        state->setFixedSlot(Slot_PendingAction, Int32Value(Action_None));
        state->setFixedSlot(Slot_PendingWrites, Int32Value(0));
        return state;
    }
};

static void
PipeToStateFinalize(FreeOp* fop, JSObject* obj)
{
    // No JSContext here, so a listener that was registered but never retracted
    // stays on the signal and dies with it. Nulling the slots still stops a
    // state that never reached PipeToFinalize from pinning the signal and the
    // handler, and from pinning everything the other slots hold.
    NativeObject* state = &obj->as<NativeObject>();
    for (uint32_t i = 0; i < PipeToState::SlotCount; i++)
        state->setFixedSlot(i, UndefinedValue());
}

static const ClassOps PipeToStateClassOps = {
    nullptr, /* addProperty */
    nullptr, /* delProperty */
    nullptr, /* getProperty */
    nullptr, /* setProperty */
    nullptr, /* enumerate */
    nullptr, /* resolve */
    nullptr, /* mayResolve */
    PipeToStateFinalize
};

const Class PipeToState::class_ = {
    "PipeToState",
    JSCLASS_HAS_RESERVED_SLOTS(PipeToState::SlotCount) |
    JSCLASS_FOREGROUND_FINALIZE,
    &PipeToStateClassOps
};

#define CLASS_SPEC(cls, nCtorArgs, nSlots, specFlags, classFlags, classOps) \
const ClassSpec cls::classSpec_ = { \
    GenericCreateConstructor<cls::constructor, nCtorArgs, gc::AllocKind::FUNCTION>, \
    GenericCreatePrototype, \
    nullptr, \
    nullptr, \
    cls##_methods, \
    cls##_properties, \
    nullptr, \
    specFlags \
}; \
\
const Class cls::class_ = { \
    #cls, \
    JSCLASS_HAS_RESERVED_SLOTS(nSlots) | \
    JSCLASS_HAS_CACHED_PROTO(JSProto_##cls) | \
    classFlags, \
    classOps, \
    &cls::classSpec_ \
}; \
\
const Class cls::protoClass_ = { \
    "object", \
    JSCLASS_HAS_CACHED_PROTO(JSProto_##cls), \
    JS_NULL_CLASS_OPS, \
    &cls::classSpec_ \
};

// Streams spec, 3.2.3., steps 1-4.
ReadableStream*
ReadableStream::createStream(JSContext* cx, HandleObject proto /* = nullptr */)
{
    RootedObject protoRoot(cx, proto);
    if (!protoRoot) {
        if (!GetBuiltinPrototype(cx, JSProto_ReadableStream, &protoRoot))
            return nullptr;
    }

    Rooted<ReadableStream*> stream(cx, NewObjectWithClassProto<ReadableStream>(cx, protoRoot));
    if (!stream)
        return nullptr;

    // Step 1: Set this.[[state]] to "readable".
    // Step 2: Set this.[[reader]] and this.[[storedError]] to undefined (implicit).
    // Step 3: Set this.[[disturbed]] to false (implicit).
    // Step 4: Set this.[[readableStreamController]] to undefined (implicit).
    stream->setFixedSlot(StreamSlot_State, Int32Value(Readable));

    return stream;
}

static MOZ_MUST_USE ReadableStreamDefaultController*
CreateReadableStreamDefaultController(JSContext* cx, Handle<ReadableStream*> stream,
                                      HandleValue underlyingSource, HandleValue size,
                                      HandleValue highWaterMarkVal);

// Streams spec, 3.2.3., steps 1-4, 8.
ReadableStream*
ReadableStream::createDefaultStream(JSContext* cx, HandleValue underlyingSource,
                                    HandleValue size, HandleValue highWaterMark,
                                    HandleObject proto /* = nullptr */)
{
    // Steps 1-4.
    Rooted<ReadableStream*> stream(cx, createStream(cx, proto));
    if (!stream)
        return nullptr;

    // Step 8.b: Set this.[[readableStreamController]] to
    //           ? Construct(ReadableStreamDefaultController,
    //                       « this, underlyingSource, size,
    //                         highWaterMark »).
    RootedObject controller(cx, CreateReadableStreamDefaultController(cx, stream,
                                                                      underlyingSource,
                                                                      size,
                                                                      highWaterMark));
    if (!controller)
        return nullptr;

    stream->setFixedSlot(StreamSlot_Controller, ObjectValue(*controller));

    return stream;
}

static MOZ_MUST_USE ReadableByteStreamController*
CreateReadableByteStreamController(JSContext* cx, Handle<ReadableStream*> stream,
                                   HandleValue underlyingByteSource,
                                   HandleValue highWaterMarkVal);

// Streams spec, 3.2.3., steps 1-4, 7.
ReadableStream*
ReadableStream::createByteStream(JSContext* cx, HandleValue underlyingSource,
                                 HandleValue highWaterMark, HandleObject proto /* = nullptr */)
{
    // Steps 1-4.
    Rooted<ReadableStream*> stream(cx, createStream(cx, proto));
    if (!stream)
        return nullptr;

    // Step 7.b: Set this.[[readableStreamController]] to
    //           ? Construct(ReadableByteStreamController,
    //                       « this, underlyingSource, highWaterMark »).
    RootedObject controller(cx, CreateReadableByteStreamController(cx, stream,
                                                                   underlyingSource,
                                                                   highWaterMark));
    if (!controller)
        return nullptr;

    stream->setFixedSlot(StreamSlot_Controller, ObjectValue(*controller));

    return stream;
}

static MOZ_MUST_USE ReadableByteStreamController*
CreateReadableByteStreamController(JSContext* cx, Handle<ReadableStream*> stream,
                                   void* underlyingSource);

ReadableStream*
ReadableStream::createExternalSourceStream(JSContext* cx, void* underlyingSource,
                                           uint8_t flags, HandleObject proto /* = nullptr */)
{
    Rooted<ReadableStream*> stream(cx, createStream(cx, proto));
    if (!stream)
        return nullptr;

    RootedNativeObject controller(cx, CreateReadableByteStreamController(cx, stream,
                                                                         underlyingSource));
    if (!controller)
        return nullptr;

    stream->setFixedSlot(StreamSlot_Controller, ObjectValue(*controller));
    AddControllerFlags(controller, flags << ControllerEmbeddingFlagsOffset);

    return stream;
}

// Streams spec, 3.2.3.
bool
ReadableStream::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    RootedValue val(cx, args.get(0));
    RootedValue underlyingSource(cx, args.get(0));
    RootedValue options(cx, args.get(1));

    // Do argument handling first to keep the right order of error reporting.
    if (underlyingSource.isUndefined()) {
        RootedObject sourceObj(cx, NewBuiltinClassInstance<PlainObject>(cx));
        if (!sourceObj)
            return false;
        underlyingSource = ObjectValue(*sourceObj);
    }
    RootedValue size(cx);
    RootedValue highWaterMark(cx);

    if (IsDictionaryArg(options)) {
        if (!GetProperty(cx, options, cx->names().size, &size))
            return false;

        if (!GetProperty(cx, options, cx->names().highWaterMark, &highWaterMark))
            return false;
    }

    if (!ThrowIfNotConstructing(cx, args, "ReadableStream"))
        return false;

    // Step 5: Let type be ? GetV(underlyingSource, "type").
    RootedValue typeVal(cx);
    if (!GetProperty(cx, underlyingSource, cx->names().type, &typeVal))
        return false;

    // Step 6: Let typeString be ? ToString(type).
    RootedString type(cx, ToString<CanGC>(cx, typeVal));
    if (!type)
        return false;

    int32_t notByteStream;
    if (!CompareStrings(cx, type, cx->names().bytes, &notByteStream))
        return false;

    // Step 7.a & 8.a (reordered): If highWaterMark is undefined, let
    //                             highWaterMark be 1 (or 0 for byte streams).
    if (highWaterMark.isUndefined())
        highWaterMark = Int32Value(notByteStream ? 1 : 0);

    RootedObject newTarget(cx, &args.newTarget().toObject());
    RootedObject proto(cx);
    if (!GetPrototypeFromConstructor(cx, newTarget, &proto))
        return false;

    Rooted<ReadableStream*> stream(cx);

    // Step 7: If typeString is "bytes",
    if (!notByteStream) {
        // Step 7.b: Set this.[[readableStreamController]] to
        //           ? Construct(ReadableByteStreamController,
        //                       « this, underlyingSource, highWaterMark »).
        stream = createByteStream(cx, underlyingSource, highWaterMark, proto);
    } else if (typeVal.isUndefined()) {
        // Step 8: Otherwise, if type is undefined,
        // Step 8.b: Set this.[[readableStreamController]] to
        //           ? Construct(ReadableStreamDefaultController,
        //                       « this, underlyingSource, size, highWaterMark »).
        stream = createDefaultStream(cx, underlyingSource, size, highWaterMark, proto);
    } else {
        // Step 9: Otherwise, throw a RangeError exception.
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAM_UNDERLYINGSOURCE_TYPE_WRONG);
        return false;
    }
    if (!stream)
        return false;

    args.rval().setObject(*stream);
    return true;
}

// Streams spec, 3.2.4.1. get locked
static MOZ_MUST_USE bool
ReadableStream_locked_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStream*> stream(cx, &args.thisv().toObject().as<ReadableStream>());

    // Step 2: Return ! IsReadableStreamLocked(this).
    args.rval().setBoolean(stream->locked());
    return true;
}

static bool
ReadableStream_locked(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStream(this) is false, throw a TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStream>, ReadableStream_locked_impl>(cx, args);
}

// Streams spec, 3.2.4.2. cancel ( reason )
static MOZ_MUST_USE bool
ReadableStream_cancel(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    // Step 1: If ! IsReadableStream(this) is false, return a promise rejected
    //         with a TypeError exception.
    if (!Is<ReadableStream>(args.thisv())) {
        ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                          nullptr, "cancel", "");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    Rooted<ReadableStream*> stream(cx, &args.thisv().toObject().as<ReadableStream>());

    // Step 2: If ! IsReadableStreamLocked(this) is true, return a promise
    //         rejected with a TypeError exception.
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAM_NOT_LOCKED, "cancel");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    // Step 3: Return ! ReadableStreamCancel(this, reason).
    RootedObject cancelPromise(cx, ReadableStream::cancel(cx, stream, args.get(0)));
    if (!cancelPromise)
        return false;
    args.rval().setObject(*cancelPromise);
    return true;
}

static MOZ_MUST_USE ReadableStreamDefaultReader*
CreateReadableStreamDefaultReader(JSContext* cx, Handle<ReadableStream*> stream,
                                  HandleObject proto = nullptr);

static MOZ_MUST_USE ReadableStreamBYOBReader*
CreateReadableStreamBYOBReader(JSContext* cx, Handle<ReadableStream*> stream,
                               HandleObject proto = nullptr);

MOZ_MUST_USE static JSObject*
ReadableStreamReaderGenericCancel(JSContext* cx, HandleNativeObject reader, HandleValue reason);

MOZ_MUST_USE static bool
ReadableStreamReaderGenericRelease(JSContext* cx, HandleNativeObject reader);

MOZ_MUST_USE static WritableStreamDefaultWriter*
CreateWritableStreamDefaultWriter(JSContext* cx, Handle<WritableStream*> stream,
                                  HandleObject proto = nullptr);

static bool
ReturnUndefined(JSContext* cx, unsigned argc, Value* vp);

MOZ_MUST_USE static JSObject*
ReadableStreamPipeTo(JSContext* cx, Handle<ReadableStream*> source, Handle<WritableStream*> dest,
                     bool preventClose, bool preventAbort, bool preventCancel,
                     HandleValue signal);

// Streams spec, 3.2.4.3. getReader()
static MOZ_MUST_USE bool
ReadableStream_getReader_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStream*> stream(cx, &args.thisv().toObject().as<ReadableStream>());
    RootedObject reader(cx);

    // Step 2: If mode is undefined, return
    //         ? AcquireReadableStreamDefaultReader(this).
    RootedValue modeVal(cx);
    HandleValue optionsVal = args.get(0);
    if (IsDictionaryArg(optionsVal)) {
        if (!GetProperty(cx, optionsVal, cx->names().mode, &modeVal))
            return false;
    }

    if (modeVal.isUndefined()) {
        reader = CreateReadableStreamDefaultReader(cx, stream);
    } else {
        // Step 3: Set mode to ? ToString(mode) (implicit).
        RootedString mode(cx, ToString<CanGC>(cx, modeVal));
        if (!mode)
            return false;

        // Step 4: If mode is "byob", return ? AcquireReadableStreamBYOBReader(this).
        int32_t notByob;
        if (!CompareStrings(cx, mode, cx->names().byob, &notByob))
            return false;
        if (notByob) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_READABLESTREAM_INVALID_READER_MODE);
            // Step 5: Throw a RangeError exception.
            return false;

        }
        reader = CreateReadableStreamBYOBReader(cx, stream);
    }

    // Reordered second part of steps 2 and 4.
    if (!reader)
        return false;
    args.rval().setObject(*reader);
    return true;
}

static bool
ReadableStream_getReader(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStream(this) is false, throw a TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStream>, ReadableStream_getReader_impl>(cx, args);
}

MOZ_MUST_USE static JSObject*
ReadableStreamAsyncIteratorResultPromise(JSContext* cx, HandleValue value, bool done)
{
    RootedObject result(cx, CreateIterResultObject(cx, value, done));
    if (!result)
        return nullptr;

    RootedValue resultVal(cx, ObjectValue(*result));
    return PromiseObject::unforgeableResolve(cx, resultVal);
}

MOZ_MUST_USE static bool
ReadableStreamAsyncIteratorReleaseReader(JSContext* cx,
                                         Handle<ReadableStreamAsyncIterator*> iterator)
{
    if (!iterator->hasReader())
        return true;

    Rooted<ReadableStreamDefaultReader*> reader(cx, iterator->reader());
    if (!ReadableStreamReaderGenericRelease(cx, reader))
        return false;

    iterator->clearReader();
    return true;
}

static bool
ReadableStreamAsyncIteratorReadFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<ReadableStreamAsyncIterator*> iterator(cx);
    iterator = TargetFromHandler<ReadableStreamAsyncIterator>(args.callee());

    RootedValue resultVal(cx, args.get(0));
    if (!resultVal.isObject()) {
        JS_ReportErrorASCII(cx, "ReadableStream reader returned a non-object result");
        return false;
    }

    RootedObject result(cx, &resultVal.toObject());
    RootedValue doneVal(cx);
    if (!GetProperty(cx, result, result, cx->names().done, &doneVal))
        return false;

    if (ToBoolean(doneVal)) {
        iterator->setDone();
        if (!ReadableStreamAsyncIteratorReleaseReader(cx, iterator))
            return false;
    }

    args.rval().set(resultVal);
    return true;
}

static bool
ReadableStreamAsyncIteratorReadRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<ReadableStreamAsyncIterator*> iterator(cx);
    iterator = TargetFromHandler<ReadableStreamAsyncIterator>(args.callee());

    RootedValue error(cx, args.get(0));
    iterator->setDone();
    if (!ReadableStreamAsyncIteratorReleaseReader(cx, iterator))
        return false;

    JS_SetPendingException(cx, error);
    return false;
}

MOZ_MUST_USE static JSObject*
ReadableStreamAsyncIteratorPerformNext(JSContext* cx,
                                       Handle<ReadableStreamAsyncIterator*> iterator)
{
    if (iterator->done() || !iterator->hasReader())
        return ReadableStreamAsyncIteratorResultPromise(cx, UndefinedHandleValue, true);

    Rooted<ReadableStreamDefaultReader*> reader(cx, iterator->reader());
    RootedObject readPromise(cx, ReadableStreamDefaultReader::read(cx, reader));
    if (!readPromise)
        return nullptr;

    RootedObject onFulfilled(cx);
    onFulfilled = NewHandler(cx, ReadableStreamAsyncIteratorReadFulfilledHandler, iterator);
    if (!onFulfilled)
        return nullptr;

    RootedObject onRejected(cx);
    onRejected = NewHandler(cx, ReadableStreamAsyncIteratorReadRejectedHandler, iterator);
    if (!onRejected)
        return nullptr;

    return JS::CallOriginalPromiseThen(cx, readPromise, onFulfilled, onRejected);
}

static bool
ReadableStreamAsyncIteratorReturnFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<ReadableStreamAsyncIteratorRequest*> request(cx);
    request = TargetFromHandler<ReadableStreamAsyncIteratorRequest>(args.callee());

    RootedValue value(cx, request->value());
    RootedObject result(cx, CreateIterResultObject(cx, value, true));
    if (!result)
        return false;

    args.rval().setObject(*result);
    return true;
}

MOZ_MUST_USE static JSObject*
ReadableStreamAsyncIteratorPerformReturn(JSContext* cx,
                                         Handle<ReadableStreamAsyncIterator*> iterator,
                                         HandleValue value)
{
    if (iterator->done() || !iterator->hasReader())
        return ReadableStreamAsyncIteratorResultPromise(cx, value, true);

    iterator->setDone();

    Rooted<ReadableStreamDefaultReader*> reader(cx, iterator->reader());
    RootedObject cancelPromise(cx);
    if (!iterator->preventCancel()) {
        cancelPromise = ReadableStreamReaderGenericCancel(cx, reader, value);
        if (!cancelPromise)
            return nullptr;
    }

    if (!ReadableStreamAsyncIteratorReleaseReader(cx, iterator))
        return nullptr;

    if (iterator->preventCancel())
        return ReadableStreamAsyncIteratorResultPromise(cx, value, true);

    Rooted<ReadableStreamAsyncIteratorRequest*> request(cx);
    request = ReadableStreamAsyncIteratorRequest::create(cx, iterator,
                                                         ReadableStreamAsyncIteratorRequest::Kind_Return,
                                                         value);
    if (!request)
        return nullptr;

    RootedObject onFulfilled(cx);
    onFulfilled = NewHandler(cx, ReadableStreamAsyncIteratorReturnFulfilledHandler, request);
    if (!onFulfilled)
        return nullptr;

    return JS::CallOriginalPromiseThen(cx, cancelPromise, onFulfilled, nullptr);
}

static bool
ReadableStreamAsyncIteratorOperationHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<ReadableStreamAsyncIteratorRequest*> request(cx);
    request = TargetFromHandler<ReadableStreamAsyncIteratorRequest>(args.callee());

    Rooted<ReadableStreamAsyncIterator*> iterator(cx, request->iterator());
    RootedValue value(cx, request->value());
    RootedObject promise(cx);
    if (request->kind() == ReadableStreamAsyncIteratorRequest::Kind_Next)
        promise = ReadableStreamAsyncIteratorPerformNext(cx, iterator);
    else
        promise = ReadableStreamAsyncIteratorPerformReturn(cx, iterator, value);
    if (!promise)
        return false;

    args.rval().setObject(*promise);
    return true;
}

MOZ_MUST_USE static JSObject*
ReadableStreamAsyncIteratorEnqueueOperation(JSContext* cx,
                                            Handle<ReadableStreamAsyncIterator*> iterator,
                                            ReadableStreamAsyncIteratorRequest::Kind kind,
                                            HandleValue value)
{
    if (!iterator->hasPendingOperation()) {
        RootedObject promise(cx);
        if (kind == ReadableStreamAsyncIteratorRequest::Kind_Next)
            promise = ReadableStreamAsyncIteratorPerformNext(cx, iterator);
        else
            promise = ReadableStreamAsyncIteratorPerformReturn(cx, iterator, value);
        if (!promise)
            return nullptr;

        iterator->setOngoingPromise(promise);
        return promise;
    }

    Rooted<ReadableStreamAsyncIteratorRequest*> request(cx);
    request = ReadableStreamAsyncIteratorRequest::create(cx, iterator, kind, value);
    if (!request)
        return nullptr;

    RootedObject onSettled(cx);
    onSettled = NewHandler(cx, ReadableStreamAsyncIteratorOperationHandler, request);
    if (!onSettled)
        return nullptr;

    RootedObject ongoingPromise(cx, iterator->ongoingPromise());
    RootedObject promise(cx);
    promise = JS::CallOriginalPromiseThen(cx, ongoingPromise, onSettled, onSettled);
    if (!promise)
        return nullptr;

    iterator->setOngoingPromise(promise);
    return promise;
}

static bool
ReadableStreamAsyncIterator_next(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<ReadableStreamAsyncIterator>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamAsyncIterator", "next");

    Rooted<ReadableStreamAsyncIterator*> iterator(cx);
    iterator = &args.thisv().toObject().as<ReadableStreamAsyncIterator>();
    RootedObject promise(cx);
    promise = ReadableStreamAsyncIteratorEnqueueOperation(cx, iterator,
                                                          ReadableStreamAsyncIteratorRequest::Kind_Next,
                                                          UndefinedHandleValue);
    if (!promise)
        return false;

    args.rval().setObject(*promise);
    return true;
}

static bool
ReadableStreamAsyncIterator_return(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<ReadableStreamAsyncIterator>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamAsyncIterator", "return");

    Rooted<ReadableStreamAsyncIterator*> iterator(cx);
    iterator = &args.thisv().toObject().as<ReadableStreamAsyncIterator>();
    RootedValue value(cx, args.get(0));
    RootedObject promise(cx);
    promise = ReadableStreamAsyncIteratorEnqueueOperation(cx, iterator,
                                                          ReadableStreamAsyncIteratorRequest::Kind_Return,
                                                          value);
    if (!promise)
        return false;

    args.rval().setObject(*promise);
    return true;
}

// Streams spec, 4.2.5. Asynchronous iteration
MOZ_MUST_USE static bool
ReadableStream_values_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStream*> stream(cx, &args.thisv().toObject().as<ReadableStream>());

    bool preventCancel = false;
    HandleValue optionsVal = args.get(0);
    if (IsDictionaryArg(optionsVal)) {
        RootedValue option(cx);
        if (!GetProperty(cx, optionsVal, cx->names().preventCancel, &option))
            return false;
        preventCancel = ToBoolean(option);
    }

    Rooted<ReadableStreamDefaultReader*> reader(cx);
    reader = CreateReadableStreamDefaultReader(cx, stream);
    if (!reader)
        return false;

    Rooted<ReadableStreamAsyncIterator*> iterator(cx);
    iterator = ReadableStreamAsyncIterator::create(cx, reader, preventCancel);
    if (!iterator)
        return false;

    args.rval().setObject(*iterator);
    return true;
}

static bool
ReadableStream_values(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStream>, ReadableStream_values_impl>(cx, args);
}

// Streams spec, 3.2.4.4. pipeThrough({ writable, readable }, options)
static MOZ_MUST_USE bool
ReadableStream_pipeThrough(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: If ! IsReadableStream(this) is false, throw a TypeError exception.
    if (!Is<ReadableStream>(args.thisv())) {
        ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                          nullptr, "pipeThrough", "");
        return false;
    }

    Rooted<ReadableStream*> stream(cx, &args.thisv().toObject().as<ReadableStream>());

    // Step 2: Let readable be ? GetV(transform, "readable").
    RootedValue transform(cx, args.get(0));
    RootedValue readableVal(cx);
    if (!GetProperty(cx, transform, cx->names().readable, &readableVal))
        return false;
    if (!Is<ReadableStream>(readableVal)) {
        ReportArgTypeError(cx, "ReadableStream.pipeThrough", "ReadableStream", readableVal);
        return false;
    }

    // Step 3: Let writable be ? GetV(transform, "writable").
    RootedValue writableVal(cx);
    if (!GetProperty(cx, transform, cx->names().writable, &writableVal))
        return false;
    if (!Is<WritableStream>(writableVal)) {
        ReportArgTypeError(cx, "ReadableStream.pipeThrough", "WritableStream", writableVal);
        return false;
    }

    bool preventClose = false;
    bool preventAbort = false;
    bool preventCancel = false;
    RootedValue signal(cx, UndefinedValue());
    HandleValue optionsVal = args.get(1);
    if (IsDictionaryArg(optionsVal)) {
        RootedValue option(cx);
        if (!GetProperty(cx, optionsVal, cx->names().preventClose, &option))
            return false;
        preventClose = ToBoolean(option);
        if (!GetProperty(cx, optionsVal, cx->names().preventAbort, &option))
            return false;
        preventAbort = ToBoolean(option);
        if (!GetProperty(cx, optionsVal, cx->names().preventCancel, &option))
            return false;
        preventCancel = ToBoolean(option);
        if (!GetProperty(cx, optionsVal, cx->names().signal, &signal))
            return false;
        if (!signal.isUndefined() && !IsAbortSignal(signal)) {
            ReportArgTypeError(cx, "ReadableStream.pipeThrough", "AbortSignal", signal);
            return false;
        }
    }

    Rooted<WritableStream*> writable(cx, &writableVal.toObject().as<WritableStream>());
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_READABLESTREAM_LOCKED);
        return false;
    }

    if (writable->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_LOCKED);
        return false;
    }

    RootedObject ignoredPromise(cx);
    ignoredPromise = ReadableStreamPipeTo(cx, stream, writable, preventClose, preventAbort,
                                          preventCancel, signal);
    if (!ignoredPromise)
        return false;

    // Step 5: Set promise.[[PromiseIsHandled]] to true.
    RootedAtom funName(cx, cx->names().empty);
    RootedFunction onRejected(cx, NewNativeFunction(cx, ReturnUndefined, 0, funName));
    if (!onRejected)
        return false;
    if (!JS::AddPromiseReactions(cx, ignoredPromise, nullptr, onRejected))
        return false;

    // Step 6: Return readable.
    args.rval().set(readableVal);
    return true;
}

// Streams spec, 3.2.4.5. pipeTo(dest, { preventClose, preventAbort, preventCancel } = {})
static MOZ_MUST_USE bool
ReadableStream_pipeTo(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: If ! IsReadableStream(this) is false, return a promise rejected
    //         with a TypeError exception.
    if (!Is<ReadableStream>(args.thisv())) {
        ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                          nullptr, "pipeTo", "");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    Rooted<ReadableStream*> stream(cx, &args.thisv().toObject().as<ReadableStream>());
    HandleValue destVal = args.get(0);

    // Step 2: If ! IsWritableStream(destination) is false, return a promise
    //         rejected with a TypeError exception.
    if (!Is<WritableStream>(destVal)) {
        ReportArgTypeError(cx, "ReadableStream.pipeTo", "WritableStream", destVal);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    bool preventClose = false;
    bool preventAbort = false;
    bool preventCancel = false;
    RootedValue signal(cx, UndefinedValue());
    HandleValue optionsVal = args.get(1);
    if (IsDictionaryArg(optionsVal)) {
        RootedValue option(cx);
        if (!GetProperty(cx, optionsVal, cx->names().preventClose, &option))
            return ReturnPromiseRejectedWithPendingError(cx, args);
        preventClose = ToBoolean(option);
        if (!GetProperty(cx, optionsVal, cx->names().preventAbort, &option))
            return ReturnPromiseRejectedWithPendingError(cx, args);
        preventAbort = ToBoolean(option);
        if (!GetProperty(cx, optionsVal, cx->names().preventCancel, &option))
            return ReturnPromiseRejectedWithPendingError(cx, args);
        preventCancel = ToBoolean(option);
        if (!GetProperty(cx, optionsVal, cx->names().signal, &signal))
            return ReturnPromiseRejectedWithPendingError(cx, args);
        if (!signal.isUndefined() && !IsAbortSignal(signal)) {
            ReportArgTypeError(cx, "ReadableStream.pipeTo", "AbortSignal", signal);
            return ReturnPromiseRejectedWithPendingError(cx, args);
        }
    }

    // Step 6: If ! IsReadableStreamLocked(this) is true, return a promise
    //         rejected with a TypeError exception.
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_READABLESTREAM_LOCKED);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    Rooted<WritableStream*> dest(cx, &destVal.toObject().as<WritableStream>());

    // Step 7: If ! IsWritableStreamLocked(destination) is true, return a
    //         promise rejected with a TypeError exception.
    if (dest->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_LOCKED);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    // Step 8: Return ! ReadableStreamPipeTo(this, destination, ...).
    RootedObject pipePromise(cx);
    pipePromise = ReadableStreamPipeTo(cx, stream, dest, preventClose, preventAbort,
                                       preventCancel, signal);
    if (!pipePromise)
        return false;

    args.rval().setObject(*pipePromise);
    return true;
}

static MOZ_MUST_USE bool
ReadableStreamTee(JSContext* cx, Handle<ReadableStream*> stream, bool cloneForBranch2,
                  MutableHandle<ReadableStream*> branch1, MutableHandle<ReadableStream*> branch2);

// Streams spec, 3.2.4.6. tee()
static MOZ_MUST_USE bool
ReadableStream_tee_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStream*> stream(cx, &args.thisv().toObject().as<ReadableStream>());

    // Step 2: Let branches be ? ReadableStreamTee(this, false).
    Rooted<ReadableStream*> branch1(cx);
    Rooted<ReadableStream*> branch2(cx);
    if (!ReadableStreamTee(cx, stream, false, &branch1, &branch2))
        return false;

    // Step 3: Return ! CreateArrayFromList(branches).
    RootedNativeObject branches(cx, NewDenseFullyAllocatedArray(cx, 2));
    if (!branches)
        return false;
    branches->setDenseInitializedLength(2);
    branches->initDenseElement(0, ObjectValue(*branch1));
    branches->initDenseElement(1, ObjectValue(*branch2));

    args.rval().setObject(*branches);
    return true;
}

static bool
ReadableStream_tee(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStream(this) is false, throw a TypeError exception
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStream>, ReadableStream_tee_impl>(cx, args);
}

static const JSFunctionSpec ReadableStream_methods[] = {
    JS_FN("cancel",         ReadableStream_cancel,      1, 0),
    JS_FN("getReader",      ReadableStream_getReader,   0, 0),
    JS_FN("pipeThrough",    ReadableStream_pipeThrough, 2, 0),
    JS_FN("pipeTo",         ReadableStream_pipeTo,      1, 0),
    JS_FN("tee",            ReadableStream_tee,         0, 0),
    JS_FN("values",         ReadableStream_values,      0, 0),
    JS_SYM_FN(asyncIterator, ReadableStream_values,      0, 0),
    JS_FS_END
};

static const JSPropertySpec ReadableStream_properties[] = {
    JS_PSG("locked", ReadableStream_locked, 0),
    JS_PS_END
};

CLASS_SPEC(ReadableStream, 0, StreamSlotCount, 0, 0, JS_NULL_CLASS_OPS);

static bool
MarkPromiseAsHandled(PromiseObject* promise)
{
    int32_t flags = promise->getFixedSlot(PromiseSlot_Flags).toInt32();
    promise->setFixedSlot(PromiseSlot_Flags, Int32Value(flags | PROMISE_FLAG_HANDLED));
    return true;
}

static bool
WritableStreamCloseQueuedOrInFlight(WritableStream* stream)
{
    return !stream->getFixedSlot(WritableStreamSlot_CloseRequest).isUndefined() ||
           !stream->getFixedSlot(WritableStreamSlot_InFlightCloseRequest).isUndefined();
}

static bool
WritableStreamHasOperationMarkedInFlight(WritableStream* stream)
{
    return !stream->getFixedSlot(WritableStreamSlot_InFlightWriteRequest).isUndefined() ||
           !stream->getFixedSlot(WritableStreamSlot_InFlightCloseRequest).isUndefined();
}

static bool
WritableStreamHasBackpressure(WritableStream* stream)
{
    return stream->getFixedSlot(WritableStreamSlot_Backpressure).toBoolean();
}

static double
WritableStreamDefaultControllerGetDesiredSize(WritableStreamDefaultController* controller)
{
    double highWaterMark = controller->getFixedSlot(WritableControllerSlot_StrategyHWM).toNumber();
    double totalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    return highWaterMark - totalSize;
}

static bool
WritableStreamDefaultControllerGetBackpressure(WritableStreamDefaultController* controller)
{
    double desiredSize = WritableStreamDefaultControllerGetDesiredSize(controller);
    return desiredSize <= 0;
}

MOZ_MUST_USE static bool
WritableStreamDefaultWriterEnsureReadyPromiseRejected(JSContext* cx,
                                                      Handle<WritableStreamDefaultWriter*> writer,
                                                      HandleValue error)
{
    RootedValue promiseVal(cx, writer->getFixedSlot(WritableWriterSlot_ReadyPromise));
    Rooted<PromiseObject*> promise(cx, &promiseVal.toObject().as<PromiseObject>());
    if (promise->state() == JS::PromiseState::Pending) {
        if (!PromiseObject::reject(cx, promise, error))
            return false;
    } else {
        RootedObject rejected(cx, PromiseObject::unforgeableReject(cx, error));
        if (!rejected)
            return false;
        promise = &rejected->as<PromiseObject>();
        writer->setFixedSlot(WritableWriterSlot_ReadyPromise, ObjectValue(*promise));
    }
    MarkPromiseAsHandled(promise);
    return true;
}

MOZ_MUST_USE static bool
WritableStreamDefaultWriterEnsureClosedPromiseRejected(JSContext* cx,
                                                       Handle<WritableStreamDefaultWriter*> writer,
                                                       HandleValue error)
{
    RootedValue promiseVal(cx, writer->getFixedSlot(WritableWriterSlot_ClosedPromise));
    Rooted<PromiseObject*> promise(cx, &promiseVal.toObject().as<PromiseObject>());
    if (promise->state() == JS::PromiseState::Pending) {
        if (!PromiseObject::reject(cx, promise, error))
            return false;
    } else {
        RootedObject rejected(cx, PromiseObject::unforgeableReject(cx, error));
        if (!rejected)
            return false;
        promise = &rejected->as<PromiseObject>();
        writer->setFixedSlot(WritableWriterSlot_ClosedPromise, ObjectValue(*promise));
    }
    MarkPromiseAsHandled(promise);
    return true;
}

MOZ_MUST_USE static bool
WritableStreamUpdateBackpressure(JSContext* cx, Handle<WritableStream*> stream, bool backpressure)
{
    MOZ_ASSERT(stream->writable());
    MOZ_ASSERT(!WritableStreamCloseQueuedOrInFlight(stream));

    bool oldBackpressure = WritableStreamHasBackpressure(stream);
    if (backpressure != oldBackpressure && HasWriter(stream)) {
        Rooted<WritableStreamDefaultWriter*> writer(cx);
        writer = &stream->getFixedSlot(WritableStreamSlot_Writer).toObject()
                  .as<WritableStreamDefaultWriter>();
        if (backpressure) {
            Rooted<PromiseObject*> readyPromise(cx, PromiseObject::createSkippingExecutor(cx));
            if (!readyPromise)
                return false;
            writer->setFixedSlot(WritableWriterSlot_ReadyPromise, ObjectValue(*readyPromise));
        } else {
            RootedValue readyVal(cx, writer->getFixedSlot(WritableWriterSlot_ReadyPromise));
            Rooted<PromiseObject*> readyPromise(cx, &readyVal.toObject().as<PromiseObject>());
            if (!PromiseObject::resolve(cx, readyPromise, UndefinedHandleValue))
                return false;
        }
    }

    stream->setFixedSlot(WritableStreamSlot_Backpressure, BooleanValue(backpressure));
    return true;
}

MOZ_MUST_USE static PromiseObject*
WritableStreamAddWriteRequest(JSContext* cx, Handle<WritableStream*> stream)
{
    Rooted<PromiseObject*> promise(cx, PromiseObject::createSkippingExecutor(cx));
    if (!promise)
        return nullptr;

    RootedValue listVal(cx, stream->getFixedSlot(WritableStreamSlot_WriteRequests));
    RootedNativeObject writeRequests(cx, &listVal.toObject().as<NativeObject>());
    RootedValue promiseVal(cx, ObjectValue(*promise));
    if (!AppendToList(cx, writeRequests, promiseVal))
        return nullptr;

    return promise;
}

MOZ_MUST_USE static bool
WritableStreamRejectQueuedWriteRequests(JSContext* cx, Handle<WritableStream*> stream,
                                        HandleValue error)
{
    RootedValue listVal(cx, stream->getFixedSlot(WritableStreamSlot_WriteRequests));
    RootedNativeObject writeRequests(cx, &listVal.toObject().as<NativeObject>());
    while (writeRequests->getDenseInitializedLength() > 0) {
        Rooted<PromiseObject*> writeRequest(cx, ShiftFromList<PromiseObject>(cx, writeRequests));
        if (!PromiseObject::reject(cx, writeRequest, error))
            return false;
    }
    return true;
}

MOZ_MUST_USE static bool
WritableStreamRejectCloseAndClosedPromiseIfNeeded(JSContext* cx, Handle<WritableStream*> stream)
{
    RootedValue storedError(cx, stream->getFixedSlot(WritableStreamSlot_StoredError));

    RootedValue closeRequestVal(cx, stream->getFixedSlot(WritableStreamSlot_CloseRequest));
    if (!closeRequestVal.isUndefined()) {
        Rooted<PromiseObject*> closeRequest(cx, &closeRequestVal.toObject().as<PromiseObject>());
        if (!PromiseObject::reject(cx, closeRequest, storedError))
            return false;
        stream->setFixedSlot(WritableStreamSlot_CloseRequest, UndefinedValue());
    }

    if (HasWriter(stream)) {
        Rooted<WritableStreamDefaultWriter*> writer(cx);
        writer = &stream->getFixedSlot(WritableStreamSlot_Writer).toObject()
                  .as<WritableStreamDefaultWriter>();
        if (!WritableStreamDefaultWriterEnsureClosedPromiseRejected(cx, writer, storedError))
            return false;
    }

    return true;
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerClearAlgorithms(WritableStreamDefaultController* controller);

MOZ_MUST_USE static JSObject*
WritableStreamDefaultControllerAbortSteps(JSContext* cx,
                                          Handle<WritableStreamDefaultController*> controller,
                                          HandleValue reason)
{
    RootedValue sink(cx, controller->getFixedSlot(WritableControllerSlot_UnderlyingSink));
    RootedObject promise(cx, PromiseInvokeOrNoop(cx, sink, cx->names().abort, reason));
    if (!promise)
        return nullptr;

    if (!WritableStreamDefaultControllerClearAlgorithms(controller))
        return nullptr;

    return promise;
}

static bool
WritableAbortFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamPendingAbortRequest*> request(cx);
    request = TargetFromHandler<WritableStreamPendingAbortRequest>(args.callee());
    Rooted<PromiseObject*> promise(cx, request->promise());
    if (!PromiseObject::resolve(cx, promise, UndefinedHandleValue))
        return false;

    Rooted<WritableStream*> stream(cx, request->stream());
    if (!WritableStreamRejectCloseAndClosedPromiseIfNeeded(cx, stream))
        return false;

    args.rval().setUndefined();
    return true;
}

static bool
WritableAbortRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamPendingAbortRequest*> request(cx);
    request = TargetFromHandler<WritableStreamPendingAbortRequest>(args.callee());
    Rooted<PromiseObject*> promise(cx, request->promise());
    if (!PromiseObject::reject(cx, promise, args.get(0)))
        return false;

    Rooted<WritableStream*> stream(cx, request->stream());
    if (!WritableStreamRejectCloseAndClosedPromiseIfNeeded(cx, stream))
        return false;

    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE static bool
WritableStreamFinishErroring(JSContext* cx, Handle<WritableStream*> stream)
{
    MOZ_ASSERT(stream->erroring());
    MOZ_ASSERT(!WritableStreamHasOperationMarkedInFlight(stream));

    SetWritableState(stream, WritableStream_Errored);
    Rooted<WritableStreamDefaultController*> controller(cx, WritableControllerFromStream(stream));
    if (!ResetQueue(cx, controller))
        return false;

    RootedValue storedError(cx, stream->getFixedSlot(WritableStreamSlot_StoredError));

    if (!WritableStreamRejectQueuedWriteRequests(cx, stream, storedError))
        return false;

    RootedValue abortRequestVal(cx, stream->getFixedSlot(WritableStreamSlot_PendingAbortRequest));
    if (abortRequestVal.isUndefined())
        return WritableStreamRejectCloseAndClosedPromiseIfNeeded(cx, stream);

    Rooted<WritableStreamPendingAbortRequest*> abortRequest(cx);
    abortRequest = &abortRequestVal.toObject().as<WritableStreamPendingAbortRequest>();
    stream->setFixedSlot(WritableStreamSlot_PendingAbortRequest, UndefinedValue());

    Rooted<PromiseObject*> abortPromise(cx, abortRequest->promise());
    if (abortRequest->wasAlreadyErroring()) {
        if (!PromiseObject::reject(cx, abortPromise, storedError))
            return false;
        return WritableStreamRejectCloseAndClosedPromiseIfNeeded(cx, stream);
    }

    RootedValue reason(cx, abortRequest->reason());
    RootedObject actionPromise(cx, WritableStreamDefaultControllerAbortSteps(cx, controller, reason));
    if (!actionPromise)
        return false;

    RootedObject onFulfilled(cx, NewHandler(cx, WritableAbortFulfilledHandler, abortRequest));
    if (!onFulfilled)
        return false;
    RootedObject onRejected(cx, NewHandler(cx, WritableAbortRejectedHandler, abortRequest));
    if (!onRejected)
        return false;
    return JS::AddPromiseReactions(cx, actionPromise, onFulfilled, onRejected);
}

MOZ_MUST_USE static bool
WritableStreamStartErroring(JSContext* cx, Handle<WritableStream*> stream, HandleValue reason)
{
    if (!stream->writable())
        return true;

    SetWritableState(stream, WritableStream_Erroring);
    stream->setFixedSlot(WritableStreamSlot_StoredError, reason);

    if (HasWriter(stream)) {
        Rooted<WritableStreamDefaultWriter*> writer(cx);
        writer = &stream->getFixedSlot(WritableStreamSlot_Writer).toObject()
                  .as<WritableStreamDefaultWriter>();
        if (!WritableStreamDefaultWriterEnsureReadyPromiseRejected(cx, writer, reason))
            return false;
    }

    Rooted<WritableStreamDefaultController*> controller(cx, WritableControllerFromStream(stream));
    if (!WritableStreamHasOperationMarkedInFlight(stream) &&
        (WritableControllerFlags(controller) & WritableControllerFlag_Started))
    {
        return WritableStreamFinishErroring(cx, stream);
    }

    return true;
}

MOZ_MUST_USE static bool
WritableStreamDealWithRejection(JSContext* cx, Handle<WritableStream*> stream,
                                HandleValue error)
{
    if (stream->writable())
        return WritableStreamStartErroring(cx, stream, error);

    if (stream->erroring())
        return WritableStreamFinishErroring(cx, stream);

    return true;
}

MOZ_MUST_USE static JSObject*
PromiseInvokeOrNoop0(JSContext* cx, HandleValue O, HandlePropertyName P)
{
    if (O.isUndefined() || O.isNull())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    RootedValue method(cx);
    if (!GetProperty(cx, O, P, &method))
        return PromiseRejectedWithPendingError(cx);

    if (method.isUndefined())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    RootedValue returnValue(cx);
    if (!Call(cx, method, O, &returnValue))
        return PromiseRejectedWithPendingError(cx);

    return PromiseObject::unforgeableResolve(cx, returnValue);
}

MOZ_MUST_USE static JSObject*
PromiseInvokeOrNoop2(JSContext* cx, HandleValue O, HandlePropertyName P,
                     HandleValue arg0, HandleValue arg1)
{
    if (O.isUndefined() || O.isNull())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    RootedValue method(cx);
    if (!GetProperty(cx, O, P, &method))
        return PromiseRejectedWithPendingError(cx);

    if (method.isUndefined())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    RootedValue returnValue(cx);
    if (!Call(cx, method, O, arg0, arg1, &returnValue))
        return PromiseRejectedWithPendingError(cx);

    return PromiseObject::unforgeableResolve(cx, returnValue);
}

MOZ_MUST_USE static bool
WritableStreamFinishInFlightWrite(JSContext* cx, Handle<WritableStream*> stream)
{
    RootedValue requestVal(cx, stream->getFixedSlot(WritableStreamSlot_InFlightWriteRequest));
    Rooted<PromiseObject*> request(cx, &requestVal.toObject().as<PromiseObject>());
    if (!PromiseObject::resolve(cx, request, UndefinedHandleValue))
        return false;
    stream->setFixedSlot(WritableStreamSlot_InFlightWriteRequest, UndefinedValue());
    return true;
}

MOZ_MUST_USE static bool
WritableStreamFinishInFlightWriteWithError(JSContext* cx, Handle<WritableStream*> stream,
                                           HandleValue error)
{
    RootedValue requestVal(cx, stream->getFixedSlot(WritableStreamSlot_InFlightWriteRequest));
    Rooted<PromiseObject*> request(cx, &requestVal.toObject().as<PromiseObject>());
    if (!PromiseObject::reject(cx, request, error))
        return false;
    stream->setFixedSlot(WritableStreamSlot_InFlightWriteRequest, UndefinedValue());
    return WritableStreamDealWithRejection(cx, stream, error);
}

MOZ_MUST_USE static bool
WritableStreamFinishInFlightClose(JSContext* cx, Handle<WritableStream*> stream)
{
    RootedValue requestVal(cx, stream->getFixedSlot(WritableStreamSlot_InFlightCloseRequest));
    Rooted<PromiseObject*> request(cx, &requestVal.toObject().as<PromiseObject>());
    if (!PromiseObject::resolve(cx, request, UndefinedHandleValue))
        return false;
    stream->setFixedSlot(WritableStreamSlot_InFlightCloseRequest, UndefinedValue());

    WritableStreamState state = WritableState(stream);
    if (state == WritableStream_Erroring) {
        stream->setFixedSlot(WritableStreamSlot_StoredError, UndefinedValue());

        RootedValue abortRequestVal(cx, stream->getFixedSlot(WritableStreamSlot_PendingAbortRequest));
        if (!abortRequestVal.isUndefined()) {
            Rooted<WritableStreamPendingAbortRequest*> abortRequest(cx);
            abortRequest = &abortRequestVal.toObject().as<WritableStreamPendingAbortRequest>();
            Rooted<PromiseObject*> abortPromise(cx, abortRequest->promise());
            if (!PromiseObject::resolve(cx, abortPromise, UndefinedHandleValue))
                return false;
            stream->setFixedSlot(WritableStreamSlot_PendingAbortRequest, UndefinedValue());
        }
    }

    SetWritableState(stream, WritableStream_Closed);
    if (HasWriter(stream)) {
        Rooted<WritableStreamDefaultWriter*> writer(cx);
        writer = &stream->getFixedSlot(WritableStreamSlot_Writer).toObject()
                  .as<WritableStreamDefaultWriter>();
        RootedValue closedVal(cx, writer->getFixedSlot(WritableWriterSlot_ClosedPromise));
        Rooted<PromiseObject*> closedPromise(cx, &closedVal.toObject().as<PromiseObject>());
        if (!PromiseObject::resolve(cx, closedPromise, UndefinedHandleValue))
            return false;
    }

    return true;
}

MOZ_MUST_USE static bool
WritableStreamFinishInFlightCloseWithError(JSContext* cx, Handle<WritableStream*> stream,
                                           HandleValue error)
{
    RootedValue requestVal(cx, stream->getFixedSlot(WritableStreamSlot_InFlightCloseRequest));
    Rooted<PromiseObject*> request(cx, &requestVal.toObject().as<PromiseObject>());
    if (!PromiseObject::reject(cx, request, error))
        return false;
    stream->setFixedSlot(WritableStreamSlot_InFlightCloseRequest, UndefinedValue());

    RootedValue abortRequestVal(cx, stream->getFixedSlot(WritableStreamSlot_PendingAbortRequest));
    if (!abortRequestVal.isUndefined()) {
        Rooted<WritableStreamPendingAbortRequest*> abortRequest(cx);
        abortRequest = &abortRequestVal.toObject().as<WritableStreamPendingAbortRequest>();
        Rooted<PromiseObject*> abortPromise(cx, abortRequest->promise());
        if (!PromiseObject::reject(cx, abortPromise, error))
            return false;
        stream->setFixedSlot(WritableStreamSlot_PendingAbortRequest, UndefinedValue());
    }

    return WritableStreamDealWithRejection(cx, stream, error);
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerAdvanceQueueIfNeeded(JSContext* cx,
                                                    Handle<WritableStreamDefaultController*> controller);

static bool
WritableSinkWriteFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<WritableStreamDefaultController>(args.callee());
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();

    if (!WritableStreamFinishInFlightWrite(cx, stream))
        return false;

    WritableStreamState state = WritableState(stream);
    MOZ_ASSERT(state == WritableStream_Writable || state == WritableStream_Erroring);

    RootedValue chunk(cx);
    if (!DequeueValue(cx, controller, &chunk))
        return false;

    if (!WritableStreamCloseQueuedOrInFlight(stream) && state == WritableStream_Writable) {
        bool backpressure = WritableStreamDefaultControllerGetBackpressure(controller);
        if (!WritableStreamUpdateBackpressure(cx, stream, backpressure))
            return false;
    }

    if (!WritableStreamDefaultControllerAdvanceQueueIfNeeded(cx, controller))
        return false;

    args.rval().setUndefined();
    return true;
}

static bool
WritableSinkWriteRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<WritableStreamDefaultController>(args.callee());
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();

    if (stream->writable() && !WritableStreamDefaultControllerClearAlgorithms(controller))
        return false;

    return WritableStreamFinishInFlightWriteWithError(cx, stream, args.get(0));
}

static bool
WritableSinkCloseFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<WritableStreamDefaultController>(args.callee());
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();

    if (!WritableStreamFinishInFlightClose(cx, stream))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
WritableSinkCloseRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<WritableStreamDefaultController>(args.callee());
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();

    return WritableStreamFinishInFlightCloseWithError(cx, stream, args.get(0));
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerClearAlgorithms(WritableStreamDefaultController* controller)
{
    controller->setFixedSlot(WritableControllerSlot_StrategySize, UndefinedValue());
    controller->setFixedSlot(WritableControllerSlot_UnderlyingSink, UndefinedValue());
    return true;
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerProcessWrite(JSContext* cx,
                                            Handle<WritableStreamDefaultController*> controller,
                                            HandleValue recordVal)
{
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();

    RootedValue listVal(cx, stream->getFixedSlot(WritableStreamSlot_WriteRequests));
    RootedNativeObject writeRequests(cx, &listVal.toObject().as<NativeObject>());
    Rooted<PromiseObject*> writeRequest(cx, ShiftFromList<PromiseObject>(cx, writeRequests));
    stream->setFixedSlot(WritableStreamSlot_InFlightWriteRequest, ObjectValue(*writeRequest));

    Rooted<WritableStreamWriteRecord*> record(cx);
    record = &recordVal.toObject().as<WritableStreamWriteRecord>();
    RootedValue chunk(cx, record->chunk());
    RootedValue sink(cx, controller->getFixedSlot(WritableControllerSlot_UnderlyingSink));
    RootedValue controllerVal(cx, ObjectValue(*controller));
    RootedObject sinkWritePromise(cx);
    sinkWritePromise = PromiseInvokeOrNoop2(cx, sink, cx->names().write, chunk, controllerVal);
    if (!sinkWritePromise)
        return false;

    RootedObject onFulfilled(cx, NewHandler(cx, WritableSinkWriteFulfilledHandler, controller));
    if (!onFulfilled)
        return false;
    RootedObject onRejected(cx, NewHandler(cx, WritableSinkWriteRejectedHandler, controller));
    if (!onRejected)
        return false;

    return JS::AddPromiseReactions(cx, sinkWritePromise, onFulfilled, onRejected);
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerProcessClose(JSContext* cx,
                                            Handle<WritableStreamDefaultController*> controller)
{
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();

    RootedValue closeRequestVal(cx, stream->getFixedSlot(WritableStreamSlot_CloseRequest));
    stream->setFixedSlot(WritableStreamSlot_InFlightCloseRequest, closeRequestVal);
    stream->setFixedSlot(WritableStreamSlot_CloseRequest, UndefinedValue());

    RootedValue ignored(cx);
    if (!DequeueValue(cx, controller, &ignored))
        return false;

    RootedValue sink(cx, controller->getFixedSlot(WritableControllerSlot_UnderlyingSink));
    RootedObject sinkClosePromise(cx, PromiseInvokeOrNoop0(cx, sink, cx->names().close));
    if (!sinkClosePromise)
        return false;

    if (!WritableStreamDefaultControllerClearAlgorithms(controller))
        return false;

    RootedObject onFulfilled(cx, NewHandler(cx, WritableSinkCloseFulfilledHandler, controller));
    if (!onFulfilled)
        return false;
    RootedObject onRejected(cx, NewHandler(cx, WritableSinkCloseRejectedHandler, controller));
    if (!onRejected)
        return false;

    return JS::AddPromiseReactions(cx, sinkClosePromise, onFulfilled, onRejected);
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerAdvanceQueueIfNeeded(JSContext* cx,
                                                    Handle<WritableStreamDefaultController*> controller)
{
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();

    if (!(WritableControllerFlags(controller) & WritableControllerFlag_Started))
        return true;

    if (!stream->getFixedSlot(WritableStreamSlot_InFlightWriteRequest).isUndefined())
        return true;

    WritableStreamState state = WritableState(stream);
    MOZ_ASSERT(state != WritableStream_Closed && state != WritableStream_Errored);

    if (state == WritableStream_Erroring)
        return WritableStreamFinishErroring(cx, stream);

    RootedValue queueVal(cx, controller->getFixedSlot(QueueContainerSlot_Queue));
    RootedNativeObject queue(cx, &queueVal.toObject().as<NativeObject>());
    if (queue->getDenseInitializedLength() == 0)
        return true;

    Rooted<QueueEntry*> entry(cx, PeekList<QueueEntry>(queue));
    RootedValue value(cx, entry->value());
    if (value.isNull())
        return WritableStreamDefaultControllerProcessClose(cx, controller);

    return WritableStreamDefaultControllerProcessWrite(cx, controller, value);
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerError(JSContext* cx,
                                     Handle<WritableStreamDefaultController*> controller,
                                     HandleValue error)
{
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();
    if (!stream->writable())
        return true;

    if (!WritableStreamDefaultControllerClearAlgorithms(controller))
        return false;
    return WritableStreamStartErroring(cx, stream, error);
}

MOZ_MUST_USE static double
WritableStreamDefaultControllerGetChunkSize(JSContext* cx,
                                            Handle<WritableStreamDefaultController*> controller,
                                            HandleValue chunk)
{
    RootedValue size(cx, controller->getFixedSlot(WritableControllerSlot_StrategySize));
    if (size.isUndefined())
        return 1;

    RootedValue rval(cx);
    if (!Call(cx, size, UndefinedHandleValue, chunk, &rval)) {
        RootedValue exn(cx);
        if (!GetAndClearException(cx, &exn))
            return 1;
        if (!WritableStreamDefaultControllerError(cx, controller, exn))
            return 1;
        return 1;
    }

    double chunkSize;
    if (!ToNumber(cx, rval, &chunkSize)) {
        RootedValue exn(cx);
        if (!GetAndClearException(cx, &exn))
            return 1;
        if (!WritableStreamDefaultControllerError(cx, controller, exn))
            return 1;
        return 1;
    }

    return chunkSize;
}

MOZ_MUST_USE static bool
WritableStreamDefaultControllerWrite(JSContext* cx,
                                     Handle<WritableStreamDefaultController*> controller,
                                     HandleValue chunk, double chunkSize)
{
    Rooted<WritableStreamWriteRecord*> record(cx, WritableStreamWriteRecord::create(cx, chunk));
    if (!record)
        return false;

    RootedValue recordVal(cx, ObjectValue(*record));
    RootedValue sizeVal(cx, NumberValue(chunkSize));
    if (!EnqueueValueWithSize(cx, controller, recordVal, sizeVal)) {
        RootedValue exn(cx);
        if (!GetAndClearException(cx, &exn))
            return false;
        return WritableStreamDefaultControllerError(cx, controller, exn);
    }

    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();
    if (!WritableStreamCloseQueuedOrInFlight(stream) && stream->writable()) {
        bool backpressure = WritableStreamDefaultControllerGetBackpressure(controller);
        if (!WritableStreamUpdateBackpressure(cx, stream, backpressure))
            return false;
    }

    return WritableStreamDefaultControllerAdvanceQueueIfNeeded(cx, controller);
}

MOZ_MUST_USE static JSObject*
WritableStreamDefaultWriterWrite(JSContext* cx, Handle<WritableStreamDefaultWriter*> writer,
                                 HandleValue chunk)
{
    Rooted<WritableStream*> stream(cx, StreamFromWriter(writer));
    Rooted<WritableStreamDefaultController*> controller(cx, WritableControllerFromStream(stream));

    double chunkSize = WritableStreamDefaultControllerGetChunkSize(cx, controller, chunk);

    if (stream != StreamFromWriter(writer)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_RELEASED);
        return PromiseRejectedWithPendingError(cx);
    }

    if (stream->errored()) {
        RootedValue storedError(cx, stream->getFixedSlot(WritableStreamSlot_StoredError));
        return PromiseObject::unforgeableReject(cx, storedError);
    }

    if (WritableStreamCloseQueuedOrInFlight(stream) || stream->closed()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_CLOSING_OR_CLOSED, "write");
        return PromiseRejectedWithPendingError(cx);
    }

    if (stream->erroring()) {
        RootedValue storedError(cx, stream->getFixedSlot(WritableStreamSlot_StoredError));
        return PromiseObject::unforgeableReject(cx, storedError);
    }

    Rooted<PromiseObject*> promise(cx, WritableStreamAddWriteRequest(cx, stream));
    if (!promise)
        return nullptr;

    if (!WritableStreamDefaultControllerWrite(cx, controller, chunk, chunkSize))
        return nullptr;

    return promise;
}

MOZ_MUST_USE static JSObject*
WritableStreamClose(JSContext* cx, Handle<WritableStream*> stream)
{
    if (stream->closed() || stream->errored()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_CLOSED_OR_ERRORED, "close");
        return PromiseRejectedWithPendingError(cx);
    }

    Rooted<PromiseObject*> promise(cx, PromiseObject::createSkippingExecutor(cx));
    if (!promise)
        return nullptr;

    stream->setFixedSlot(WritableStreamSlot_CloseRequest, ObjectValue(*promise));

    if (HasWriter(stream) && WritableStreamHasBackpressure(stream) && stream->writable()) {
        Rooted<WritableStreamDefaultWriter*> writer(cx);
        writer = &stream->getFixedSlot(WritableStreamSlot_Writer).toObject()
                  .as<WritableStreamDefaultWriter>();
        RootedValue readyVal(cx, writer->getFixedSlot(WritableWriterSlot_ReadyPromise));
        Rooted<PromiseObject*> readyPromise(cx, &readyVal.toObject().as<PromiseObject>());
        if (!PromiseObject::resolve(cx, readyPromise, UndefinedHandleValue))
            return nullptr;
    }

    Rooted<WritableStreamDefaultController*> controller(cx, WritableControllerFromStream(stream));
    RootedValue closeSentinel(cx, NullValue());
    RootedValue sizeVal(cx, Int32Value(0));
    if (!EnqueueValueWithSize(cx, controller, closeSentinel, sizeVal))
        return nullptr;

    if (!WritableStreamDefaultControllerAdvanceQueueIfNeeded(cx, controller))
        return nullptr;

    return promise;
}

MOZ_MUST_USE static JSObject*
WritableStreamDefaultWriterCloseWithErrorPropagation(JSContext* cx,
                                                     Handle<WritableStreamDefaultWriter*> writer)
{
    Rooted<WritableStream*> stream(cx, StreamFromWriter(writer));
    if (WritableStreamCloseQueuedOrInFlight(stream) || stream->closed())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    if (stream->errored()) {
        RootedValue storedError(cx, stream->getFixedSlot(WritableStreamSlot_StoredError));
        return PromiseObject::unforgeableReject(cx, storedError);
    }

    return WritableStreamClose(cx, stream);
}

MOZ_MUST_USE static JSObject*
WritableStreamAbort(JSContext* cx, Handle<WritableStream*> stream, HandleValue reason)
{
    if (stream->closed() || stream->errored())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    RootedValue pendingAbortVal(cx, stream->getFixedSlot(WritableStreamSlot_PendingAbortRequest));
    if (!pendingAbortVal.isUndefined()) {
        Rooted<WritableStreamPendingAbortRequest*> pending(cx);
        pending = &pendingAbortVal.toObject().as<WritableStreamPendingAbortRequest>();
        return pending->promise();
    }

    bool wasAlreadyErroring = stream->erroring();
    RootedValue abortReason(cx, reason);
    if (wasAlreadyErroring)
        abortReason.setUndefined();

    Rooted<PromiseObject*> promise(cx, PromiseObject::createSkippingExecutor(cx));
    if (!promise)
        return nullptr;

    Rooted<WritableStreamPendingAbortRequest*> request(cx);
    request = WritableStreamPendingAbortRequest::create(cx, stream, promise, abortReason,
                                                        wasAlreadyErroring);
    if (!request)
        return nullptr;

    stream->setFixedSlot(WritableStreamSlot_PendingAbortRequest, ObjectValue(*request));

    if (!wasAlreadyErroring && !WritableStreamStartErroring(cx, stream, abortReason))
        return nullptr;

    return promise;
}

MOZ_MUST_USE static bool
WritableStreamDefaultWriterRelease(JSContext* cx,
                                   Handle<WritableStreamDefaultWriter*> writer)
{
    Rooted<WritableStream*> stream(cx, StreamFromWriter(writer));
    MOZ_ASSERT(&stream->getFixedSlot(WritableStreamSlot_Writer).toObject() == writer);

    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_RELEASED);
    RootedValue exn(cx);
    if (!GetAndClearException(cx, &exn))
        return false;

    if (!WritableStreamDefaultWriterEnsureReadyPromiseRejected(cx, writer, exn))
        return false;
    if (!WritableStreamDefaultWriterEnsureClosedPromiseRejected(cx, writer, exn))
        return false;

    stream->setFixedSlot(WritableStreamSlot_Writer, UndefinedValue());
    writer->setFixedSlot(WritableWriterSlot_Stream, UndefinedValue());
    return true;
}

MOZ_MUST_USE static WritableStreamDefaultWriter*
CreateWritableStreamDefaultWriter(JSContext* cx, Handle<WritableStream*> stream,
                                  HandleObject protoArg)
{
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_LOCKED);
        return nullptr;
    }

    RootedObject proto(cx, protoArg);
    if (!proto) {
        if (!GetBuiltinPrototype(cx, JSProto_WritableStreamDefaultWriter, &proto))
            return nullptr;
    }

    Rooted<WritableStreamDefaultWriter*> writer(cx);
    writer = NewObjectWithClassProto<WritableStreamDefaultWriter>(cx, proto);
    if (!writer)
        return nullptr;

    writer->setFixedSlot(WritableWriterSlot_Stream, ObjectValue(*stream));
    stream->setFixedSlot(WritableStreamSlot_Writer, ObjectValue(*writer));

    RootedObject readyPromise(cx);
    RootedObject closedPromise(cx);
    if (stream->writable()) {
        if (!WritableStreamCloseQueuedOrInFlight(stream) && WritableStreamHasBackpressure(stream))
            readyPromise = PromiseObject::createSkippingExecutor(cx);
        else
            readyPromise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
        closedPromise = PromiseObject::createSkippingExecutor(cx);
    } else if (stream->closed()) {
        readyPromise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
        closedPromise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
    } else {
        RootedValue storedError(cx, stream->getFixedSlot(WritableStreamSlot_StoredError));
        readyPromise = PromiseObject::unforgeableReject(cx, storedError);
        closedPromise = PromiseObject::unforgeableReject(cx, storedError);
        if (!readyPromise || !closedPromise)
            return nullptr;
        MarkPromiseAsHandled(&readyPromise->as<PromiseObject>());
        MarkPromiseAsHandled(&closedPromise->as<PromiseObject>());
    }
    if (!readyPromise || !closedPromise)
        return nullptr;

    writer->setFixedSlot(WritableWriterSlot_ReadyPromise, ObjectValue(*readyPromise));
    writer->setFixedSlot(WritableWriterSlot_ClosedPromise, ObjectValue(*closedPromise));
    return writer;
}

static bool
WritableStartFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<WritableStreamDefaultController>(args.callee());
    AddWritableControllerFlags(controller, WritableControllerFlag_Started);
    if (!WritableStreamDefaultControllerAdvanceQueueIfNeeded(cx, controller))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
WritableStartRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<WritableStreamDefaultController>(args.callee());
    AddWritableControllerFlags(controller, WritableControllerFlag_Started);
    Rooted<WritableStream*> stream(cx);
    stream = &controller->getFixedSlot(WritableControllerSlot_Stream).toObject()
              .as<WritableStream>();
    return WritableStreamDealWithRejection(cx, stream, args.get(0));
}

MOZ_MUST_USE static WritableStreamDefaultController*
CreateWritableStreamDefaultController(JSContext* cx, Handle<WritableStream*> stream,
                                      HandleValue underlyingSink, HandleValue size,
                                      HandleValue highWaterMarkVal)
{
    RootedObject proto(cx);
    if (!GetBuiltinPrototype(cx, JSProto_WritableStreamDefaultController, &proto))
        return nullptr;

    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = NewObjectWithClassProto<WritableStreamDefaultController>(cx, proto);
    if (!controller)
        return nullptr;

    controller->setFixedSlot(WritableControllerSlot_Stream, ObjectValue(*stream));
    controller->setFixedSlot(WritableControllerSlot_UnderlyingSink, underlyingSink);
    controller->setFixedSlot(WritableControllerSlot_StrategySize, size);
    controller->setFixedSlot(WritableControllerSlot_Flags, Int32Value(0));

    if (!ResetQueue(cx, controller))
        return nullptr;

    double highWaterMark;
    if (!ValidateAndNormalizeQueuingStrategy(cx, size, highWaterMarkVal, &highWaterMark))
        return nullptr;
    controller->setFixedSlot(WritableControllerSlot_StrategyHWM, NumberValue(highWaterMark));

    stream->setFixedSlot(WritableStreamSlot_Controller, ObjectValue(*controller));

    bool backpressure = WritableStreamDefaultControllerGetBackpressure(controller);
    stream->setFixedSlot(WritableStreamSlot_Backpressure, BooleanValue(backpressure));

    RootedValue startResult(cx);
    RootedValue controllerVal(cx, ObjectValue(*controller));
    if (underlyingSink.isUndefined() || underlyingSink.isNull()) {
        startResult.setUndefined();
    } else if (!InvokeOrNoop(cx, underlyingSink, cx->names().start, controllerVal, &startResult)) {
        return nullptr;
    }

    RootedObject startPromise(cx, PromiseObject::unforgeableResolve(cx, startResult));
    if (!startPromise)
        return nullptr;

    RootedObject onFulfilled(cx, NewHandler(cx, WritableStartFulfilledHandler, controller));
    if (!onFulfilled)
        return nullptr;
    RootedObject onRejected(cx, NewHandler(cx, WritableStartRejectedHandler, controller));
    if (!onRejected)
        return nullptr;

    if (!JS::AddPromiseReactions(cx, startPromise, onFulfilled, onRejected))
        return nullptr;

    return controller;
}

WritableStream*
WritableStream::create(JSContext* cx, HandleValue underlyingSink, HandleValue size,
                       HandleValue highWaterMark, HandleObject protoArg)
{
    RootedObject proto(cx, protoArg);
    if (!proto) {
        if (!GetBuiltinPrototype(cx, JSProto_WritableStream, &proto))
            return nullptr;
    }

    Rooted<WritableStream*> stream(cx, NewObjectWithClassProto<WritableStream>(cx, proto));
    if (!stream)
        return nullptr;

    SetWritableState(stream, WritableStream_Writable);
    stream->setFixedSlot(WritableStreamSlot_StoredError, UndefinedValue());
    stream->setFixedSlot(WritableStreamSlot_InFlightWriteRequest, UndefinedValue());
    stream->setFixedSlot(WritableStreamSlot_CloseRequest, UndefinedValue());
    stream->setFixedSlot(WritableStreamSlot_InFlightCloseRequest, UndefinedValue());
    stream->setFixedSlot(WritableStreamSlot_PendingAbortRequest, UndefinedValue());
    stream->setFixedSlot(WritableStreamSlot_Backpressure, BooleanValue(false));

    RootedNativeObject writeRequests(cx, SetNewList(cx, stream, WritableStreamSlot_WriteRequests));
    if (!writeRequests)
        return nullptr;

    if (!CreateWritableStreamDefaultController(cx, stream, underlyingSink, size, highWaterMark))
        return nullptr;

    return stream;
}

bool
WritableStream::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    if (!ThrowIfNotConstructing(cx, args, "WritableStream"))
        return false;

    RootedValue underlyingSink(cx, args.get(0));
    if (underlyingSink.isUndefined() || underlyingSink.isNull()) {
        underlyingSink.setUndefined();
    } else if (!underlyingSink.isObject()) {
        ReportArgTypeError(cx, "WritableStream", "object", underlyingSink);
        return false;
    }

    RootedValue typeVal(cx);
    if (!underlyingSink.isUndefined()) {
        if (!GetProperty(cx, underlyingSink, cx->names().type, &typeVal))
            return false;
        if (!typeVal.isUndefined()) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_WRITABLESTREAM_UNDERLYINGSINK_TYPE_WRONG);
            return false;
        }
    }

    RootedValue size(cx);
    RootedValue highWaterMark(cx);
    HandleValue strategyVal = args.get(1);
    if (IsDictionaryArg(strategyVal)) {
        if (!GetProperty(cx, strategyVal, cx->names().size, &size))
            return false;
        if (!GetProperty(cx, strategyVal, cx->names().highWaterMark, &highWaterMark))
            return false;
    }
    if (highWaterMark.isUndefined())
        highWaterMark.setInt32(1);

    RootedObject newTarget(cx, &args.newTarget().toObject());
    RootedObject proto(cx);
    if (!GetPrototypeFromConstructor(cx, newTarget, &proto))
        return false;

    Rooted<WritableStream*> stream(cx, WritableStream::create(cx, underlyingSink, size,
                                                              highWaterMark, proto));
    if (!stream)
        return false;

    args.rval().setObject(*stream);
    return true;
}

static bool
WritableStream_locked_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<WritableStream*> stream(cx, &args.thisv().toObject().as<WritableStream>());
    args.rval().setBoolean(stream->locked());
    return true;
}

static bool
WritableStream_locked(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<WritableStream>, WritableStream_locked_impl>(cx, args);
}

static bool
WritableStream_abort(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStream>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "WritableStream", "abort");

    Rooted<WritableStream*> stream(cx, &args.thisv().toObject().as<WritableStream>());
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_LOCKED);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    RootedObject promise(cx, WritableStreamAbort(cx, stream, args.get(0)));
    if (!promise)
        return false;
    args.rval().setObject(*promise);
    return true;
}

static bool
WritableStream_close(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStream>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "WritableStream", "close");

    Rooted<WritableStream*> stream(cx, &args.thisv().toObject().as<WritableStream>());
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_LOCKED);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    if (WritableStreamCloseQueuedOrInFlight(stream)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_CLOSE_QUEUED);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    if (stream->closed()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_CLOSING_OR_CLOSED, "close");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    RootedObject promise(cx, WritableStreamClose(cx, stream));
    if (!promise)
        return false;
    args.rval().setObject(*promise);
    return true;
}

static bool
WritableStream_getWriter_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<WritableStream*> stream(cx, &args.thisv().toObject().as<WritableStream>());
    RootedObject proto(cx);
    if (!GetBuiltinPrototype(cx, JSProto_WritableStreamDefaultWriter, &proto))
        return false;

    RootedObject writer(cx, CreateWritableStreamDefaultWriter(cx, stream, proto));
    if (!writer)
        return false;
    args.rval().setObject(*writer);
    return true;
}

static bool
WritableStream_getWriter(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<WritableStream>, WritableStream_getWriter_impl>(cx, args);
}

static const JSFunctionSpec WritableStream_methods[] = {
    JS_FN("abort",    WritableStream_abort,     1, 0),
    JS_FN("close",    WritableStream_close,     0, 0),
    JS_FN("getWriter", WritableStream_getWriter, 0, 0),
    JS_FS_END
};

static const JSPropertySpec WritableStream_properties[] = {
    JS_PSG("locked", WritableStream_locked, 0),
    JS_PS_END
};

CLASS_SPEC(WritableStream, 0, WritableStreamSlotCount, 0, 0, JS_NULL_CLASS_OPS);

bool
WritableStreamDefaultWriter::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    if (!ThrowIfNotConstructing(cx, args, "WritableStreamDefaultWriter"))
        return false;

    if (!Is<WritableStream>(args.get(0))) {
        ReportArgTypeError(cx, "WritableStreamDefaultWriter", "WritableStream", args.get(0));
        return false;
    }

    Rooted<WritableStream*> stream(cx, &args.get(0).toObject().as<WritableStream>());
    RootedObject writer(cx, CreateWritableStreamDefaultWriter(cx, stream));
    if (!writer)
        return false;

    args.rval().setObject(*writer);
    return true;
}

static bool
WritableStreamDefaultWriter_closed(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStreamDefaultWriter>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "WritableStreamDefaultWriter", "get closed");
    NativeObject* writer = &args.thisv().toObject().as<NativeObject>();
    args.rval().set(writer->getFixedSlot(WritableWriterSlot_ClosedPromise));
    return true;
}

static bool
WritableStreamDefaultWriter_ready(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStreamDefaultWriter>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "WritableStreamDefaultWriter", "get ready");
    NativeObject* writer = &args.thisv().toObject().as<NativeObject>();
    args.rval().set(writer->getFixedSlot(WritableWriterSlot_ReadyPromise));
    return true;
}

static bool
WritableStreamDefaultWriter_desiredSize(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStreamDefaultWriter>(args.thisv())) {
        ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                          nullptr, "get desiredSize", "");
        return false;
    }

    Rooted<WritableStreamDefaultWriter*> writer(cx);
    writer = &args.thisv().toObject().as<WritableStreamDefaultWriter>();
    if (writer->getFixedSlot(WritableWriterSlot_Stream).isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_WRITABLESTREAM_RELEASED);
        return false;
    }

    Rooted<WritableStream*> stream(cx, StreamFromWriter(writer));
    if (stream->errored() || stream->erroring()) {
        args.rval().setNull();
        return true;
    }
    if (stream->closed()) {
        args.rval().setInt32(0);
        return true;
    }

    args.rval().setNumber(WritableStreamDefaultControllerGetDesiredSize(
        WritableControllerFromStream(stream)));
    return true;
}

static bool
WritableStreamDefaultWriter_abort(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStreamDefaultWriter>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "WritableStreamDefaultWriter", "abort");

    Rooted<WritableStreamDefaultWriter*> writer(cx);
    writer = &args.thisv().toObject().as<WritableStreamDefaultWriter>();
    if (writer->getFixedSlot(WritableWriterSlot_Stream).isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_NOT_OWNED, "abort");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    Rooted<WritableStream*> stream(cx, StreamFromWriter(writer));
    RootedObject promise(cx, WritableStreamAbort(cx, stream, args.get(0)));
    if (!promise)
        return false;
    args.rval().setObject(*promise);
    return true;
}

static bool
WritableStreamDefaultWriter_close(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStreamDefaultWriter>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "WritableStreamDefaultWriter", "close");

    Rooted<WritableStreamDefaultWriter*> writer(cx);
    writer = &args.thisv().toObject().as<WritableStreamDefaultWriter>();
    if (writer->getFixedSlot(WritableWriterSlot_Stream).isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_NOT_OWNED, "close");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    Rooted<WritableStream*> stream(cx, StreamFromWriter(writer));
    if (WritableStreamCloseQueuedOrInFlight(stream) || stream->closed()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_CLOSING_OR_CLOSED, "close");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    RootedObject promise(cx, WritableStreamClose(cx, stream));
    if (!promise)
        return false;
    args.rval().setObject(*promise);
    return true;
}

static bool
WritableStreamDefaultWriter_releaseLock(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStreamDefaultWriter>(args.thisv())) {
        ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                          nullptr, "releaseLock", "");
        return false;
    }

    Rooted<WritableStreamDefaultWriter*> writer(cx);
    writer = &args.thisv().toObject().as<WritableStreamDefaultWriter>();
    if (writer->getFixedSlot(WritableWriterSlot_Stream).isUndefined()) {
        args.rval().setUndefined();
        return true;
    }

    if (!WritableStreamDefaultWriterRelease(cx, writer))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
WritableStreamDefaultWriter_write(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<WritableStreamDefaultWriter>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "WritableStreamDefaultWriter", "write");

    Rooted<WritableStreamDefaultWriter*> writer(cx);
    writer = &args.thisv().toObject().as<WritableStreamDefaultWriter>();
    if (writer->getFixedSlot(WritableWriterSlot_Stream).isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_NOT_OWNED, "write");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    RootedObject promise(cx, WritableStreamDefaultWriterWrite(cx, writer, args.get(0)));
    if (!promise)
        return false;
    args.rval().setObject(*promise);
    return true;
}

static const JSPropertySpec WritableStreamDefaultWriter_properties[] = {
    JS_PSG("closed", WritableStreamDefaultWriter_closed, 0),
    JS_PSG("desiredSize", WritableStreamDefaultWriter_desiredSize, 0),
    JS_PSG("ready", WritableStreamDefaultWriter_ready, 0),
    JS_PS_END
};

static const JSFunctionSpec WritableStreamDefaultWriter_methods[] = {
    JS_FN("abort",       WritableStreamDefaultWriter_abort,       1, 0),
    JS_FN("close",       WritableStreamDefaultWriter_close,       0, 0),
    JS_FN("releaseLock", WritableStreamDefaultWriter_releaseLock, 0, 0),
    JS_FN("write",       WritableStreamDefaultWriter_write,       1, 0),
    JS_FS_END
};

CLASS_SPEC(WritableStreamDefaultWriter, 1, WritableWriterSlotCount,
           0, 0, JS_NULL_CLASS_OPS);

bool
WritableStreamDefaultController::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_CONSTRUCTOR,
                              "WritableStreamDefaultController");
    return false;
}

static bool
WritableStreamDefaultController_error_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<WritableStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<WritableStreamDefaultController>();
    if (!WritableStreamDefaultControllerError(cx, controller, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
WritableStreamDefaultController_error(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<WritableStreamDefaultController>,
                                WritableStreamDefaultController_error_impl>(cx, args);
}

static const JSPropertySpec WritableStreamDefaultController_properties[] = {
    JS_PS_END
};

static const JSFunctionSpec WritableStreamDefaultController_methods[] = {
    JS_FN("error", WritableStreamDefaultController_error, 1, 0),
    JS_FS_END
};

CLASS_SPEC(WritableStreamDefaultController, 0, WritableControllerSlotCount,
           0, 0, JS_NULL_CLASS_OPS);

MOZ_MUST_USE static bool
PipeToStep(JSContext* cx, Handle<PipeToState*> state);

static bool
PipeToClosedIgnoredHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    args.rval().setUndefined();
    return true;
}

// Removes the abort listener and drops the state's references to the signal and
// the handler. Idempotent, and safe to call when nothing was ever registered
// (the already-aborted path in PipeToFollowSignal returns before adding one).
MOZ_MUST_USE static bool
PipeToUnfollowSignal(JSContext* cx, Handle<PipeToState*> state)
{
    RootedValue signal(cx, state->signal());
    RootedValue abortAlgorithm(cx, state->abortAlgorithm());

    // Clear first: if removal runs JS that re-enters, the slots are already
    // empty and a second call is a no-op rather than a double remove.
    state->setFixedSlot(PipeToState::Slot_Signal, UndefinedValue());
    state->setFixedSlot(PipeToState::Slot_AbortAlgorithm, UndefinedValue());

    if (!signal.isObject() || !abortAlgorithm.isObject())
        return true;

    RootedValue removeListener(cx);
    if (!GetProperty(cx, signal, cx->names().removeEventListener, &removeListener))
        return false;
    if (removeListener.isUndefined())
        return true;

    RootedValue eventType(cx, StringValue(cx->names().abort));
    RootedValue rval(cx);
    return Call(cx, removeListener, signal, eventType, abortAlgorithm, &rval);
}

MOZ_MUST_USE static bool
PipeToFinalize(JSContext* cx, Handle<PipeToState*> state, HandleValue error, bool hasError)
{
    if (!PipeToUnfollowSignal(cx, state))
        return false;

    Rooted<WritableStreamDefaultWriter*> writer(cx, state->writer());
    if (!writer->getFixedSlot(WritableWriterSlot_Stream).isUndefined()) {
        if (!WritableStreamDefaultWriterRelease(cx, writer))
            return false;
    }

    RootedNativeObject reader(cx, state->reader());
    if (!reader->getFixedSlot(ReaderSlot_Stream).isUndefined()) {
        if (!ReadableStreamReaderGenericRelease(cx, reader))
            return false;
    }

    RootedValue closedVal(cx, reader->getFixedSlot(ReaderSlot_ClosedPromise));
    if (closedVal.isObject()) {
        RootedObject closedPromise(cx, &closedVal.toObject());
        RootedObject onClosed(cx, NewHandler(cx, PipeToClosedIgnoredHandler, state));
        if (!onClosed)
            return false;
        if (!JS::AddPromiseReactions(cx, closedPromise, onClosed, onClosed))
            return false;
    }

    Rooted<PromiseObject*> promise(cx, state->promise());
    if (hasError)
        return PromiseObject::reject(cx, promise, error);
    return PromiseObject::resolve(cx, promise, UndefinedHandleValue);
}

static bool
PipeToActionFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    RootedValue error(cx, state->storedError());
    if (!PipeToFinalize(cx, state, error, state->hasError()))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
PipeToActionRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    if (!PipeToFinalize(cx, state, args.get(0), true))
        return false;
    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE static bool
PipeToWaitForAction(JSContext* cx, Handle<PipeToState*> state, HandleObject actionPromise,
                    HandleValue error, bool hasError)
{
    if (hasError)
        state->setError(error);

    RootedObject onFulfilled(cx, NewHandler(cx, PipeToActionFulfilledHandler, state));
    if (!onFulfilled)
        return false;
    RootedObject onRejected(cx, NewHandler(cx, PipeToActionRejectedHandler, state));
    if (!onRejected)
        return false;

    return JS::AddPromiseReactions(cx, actionPromise, onFulfilled, onRejected);
}

MOZ_MUST_USE static bool
PipeToPerformPendingAction(JSContext* cx, Handle<PipeToState*> state)
{
    PipeToState::PendingAction action = state->pendingAction();
    state->setPendingAction(PipeToState::Action_None);

    RootedValue error(cx, state->storedError());
    RootedObject actionPromise(cx);

    if (action == PipeToState::Action_AbortDest) {
        Rooted<WritableStream*> dest(cx, state->dest());
        actionPromise = WritableStreamAbort(cx, dest, error);
    } else if (action == PipeToState::Action_CancelSource) {
        Rooted<ReadableStream*> source(cx, state->source());
        actionPromise = ReadableStream::cancel(cx, source, error);
    } else if (action == PipeToState::Action_CloseDest) {
        Rooted<WritableStreamDefaultWriter*> writer(cx, state->writer());
        actionPromise = WritableStreamDefaultWriterCloseWithErrorPropagation(cx, writer);
    } else {
        return PipeToFinalize(cx, state, error, state->hasError());
    }

    if (!actionPromise)
        return false;
    return PipeToWaitForAction(cx, state, actionPromise, error, state->hasError());
}

// Performs the deferred shutdown action once nothing is in flight any more.
MOZ_MUST_USE static bool
PipeToMaybePerformPendingAction(JSContext* cx, Handle<PipeToState*> state)
{
    if (state->shuttingDown() &&
        state->pendingAction() != PipeToState::Action_None &&
        state->pendingWrites() == 0 &&
        !state->reading() &&
        !state->hasPendingChunk())
    {
        return PipeToPerformPendingAction(cx, state);
    }

    return true;
}

MOZ_MUST_USE static bool
PipeToShutdown(JSContext* cx, Handle<PipeToState*> state, HandleValue error, bool hasError,
               PipeToState::PendingAction action)
{
    if (state->shuttingDown())
        return true;

    state->setShuttingDown();
    if (hasError)
        state->setError(error);
    state->setPendingAction(action);

    // A read that is already in flight may still deliver a chunk that must be
    // written before the action runs.
    if ((state->pendingWrites() > 0 || state->reading() || state->hasPendingChunk()) &&
        state->dest()->writable() &&
        !WritableStreamCloseQueuedOrInFlight(state->dest()))
    {
        return true;
    }

    return PipeToPerformPendingAction(cx, state);
}

MOZ_MUST_USE static bool
PipeToShutdown(JSContext* cx, Handle<PipeToState*> state)
{
    RootedValue error(cx, UndefinedValue());
    return PipeToShutdown(cx, state, error, false, PipeToState::Action_Finalize);
}

MOZ_MUST_USE static bool
PipeToShutdownWithError(JSContext* cx, Handle<PipeToState*> state, HandleValue error)
{
    return PipeToShutdown(cx, state, error, true, PipeToState::Action_Finalize);
}

MOZ_MUST_USE static bool
PipeToShutdownWithTypeError(JSContext* cx, Handle<PipeToState*> state)
{
    RootedValue error(cx);
    if (!GetAndClearException(cx, &error))
        return false;
    return PipeToShutdownWithError(cx, state, error);
}

MOZ_MUST_USE static bool
PipeToGetWriterDesiredSize(JSContext* cx, Handle<WritableStreamDefaultWriter*> writer,
                           bool* hasSize, double* size)
{
    Rooted<WritableStream*> stream(cx, StreamFromWriter(writer));
    if (stream->errored() || stream->erroring()) {
        *hasSize = false;
        return true;
    }
    if (stream->closed()) {
        *hasSize = true;
        *size = 0;
        return true;
    }

    *hasSize = true;
    *size = WritableStreamDefaultControllerGetDesiredSize(WritableControllerFromStream(stream));
    return true;
}

static bool PipeToWriteFulfilledHandler(JSContext* cx, unsigned argc, Value* vp);
static bool PipeToWriteRejectedHandler(JSContext* cx, unsigned argc, Value* vp);

static bool
PipeToReadyFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));

    // The writer can take a chunk now; deliver the one the read handler parked.
    if (state->hasPendingChunk()) {
        RootedValue chunk(cx, state->pendingChunk());
        state->clearHasPendingChunk();

        Rooted<WritableStreamDefaultWriter*> writer(cx, state->writer());
        RootedObject writePromise(cx, WritableStreamDefaultWriterWrite(cx, writer, chunk));
        if (!writePromise)
            return false;

        state->addPendingWrite();

        RootedObject onWriteFulfilled(cx, NewHandler(cx, PipeToWriteFulfilledHandler, state));
        if (!onWriteFulfilled)
            return false;
        RootedObject onWriteRejected(cx, NewHandler(cx, PipeToWriteRejectedHandler, state));
        if (!onWriteRejected)
            return false;
        if (!JS::AddPromiseReactions(cx, writePromise, onWriteFulfilled, onWriteRejected))
            return false;
    }

    if (!PipeToStep(cx, state))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
PipeToReadyRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    // A parked chunk is dropped; PipeToStep sees the errored dest and shuts down.
    state->clearHasPendingChunk();
    if (!PipeToStep(cx, state))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
PipeToWriteFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    state->finishPendingWrite();

    if (!state->shuttingDown() && !PipeToStep(cx, state))
        return false;
    args.rval().setUndefined();
    return PipeToMaybePerformPendingAction(cx, state);
}

static bool
PipeToWriteRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    state->finishPendingWrite();

    if (!state->shuttingDown() && !PipeToStep(cx, state))
        return false;
    args.rval().setUndefined();
    return PipeToMaybePerformPendingAction(cx, state);
}

static bool
PipeToReadFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    state->clearReading();

    RootedValue resultVal(cx, args.get(0));
    if (!resultVal.isObject()) {
        JS_ReportErrorASCII(cx, "ReadableStream reader returned a non-object result");
        return PipeToShutdownWithTypeError(cx, state);
    }

    RootedObject result(cx, &resultVal.toObject());
    RootedValue doneVal(cx);
    if (!GetProperty(cx, result, result, cx->names().done, &doneVal))
        return false;
    bool done = ToBoolean(doneVal);

    // A chunk that was already read still has to be written, even when a
    // shutdown is under way: the pending action waits for it through
    // pendingWrites() and hasPendingChunk().
    bool canWrite = !done && state->dest()->writable() &&
                    !WritableStreamCloseQueuedOrInFlight(state->dest());

    if (canWrite) {
        RootedValue chunk(cx);
        if (!GetProperty(cx, result, result, cx->names().value, &chunk))
            return false;

        Rooted<WritableStreamDefaultWriter*> writer(cx, state->writer());

        bool hasSize;
        double desiredSize;
        if (!PipeToGetWriterDesiredSize(cx, writer, &hasSize, &desiredSize))
            return false;
        if (!hasSize || desiredSize <= 0) {
            state->setPendingChunk(chunk);
            state->setHasPendingChunk();

            RootedValue readyVal(cx, writer->getFixedSlot(WritableWriterSlot_ReadyPromise));
            RootedObject readyPromise(cx, &readyVal.toObject());
            RootedObject onReadyFulfilled(cx, NewHandler(cx, PipeToReadyFulfilledHandler, state));
            if (!onReadyFulfilled)
                return false;
            RootedObject onReadyRejected(cx, NewHandler(cx, PipeToReadyRejectedHandler, state));
            if (!onReadyRejected)
                return false;
            if (!JS::AddPromiseReactions(cx, readyPromise, onReadyFulfilled, onReadyRejected))
                return false;

            args.rval().setUndefined();
            return PipeToMaybePerformPendingAction(cx, state);
        }

        RootedObject writePromise(cx, WritableStreamDefaultWriterWrite(cx, writer, chunk));
        if (!writePromise)
            return false;

        state->addPendingWrite();

        RootedObject onFulfilled(cx, NewHandler(cx, PipeToWriteFulfilledHandler, state));
        if (!onFulfilled)
            return false;
        RootedObject onRejected(cx, NewHandler(cx, PipeToWriteRejectedHandler, state));
        if (!onRejected)
            return false;
        if (!JS::AddPromiseReactions(cx, writePromise, onFulfilled, onRejected))
            return false;
    }

    args.rval().setUndefined();

    if (done) {
        if (state->shuttingDown())
            return PipeToMaybePerformPendingAction(cx, state);
        if (state->preventClose())
            return PipeToShutdown(cx, state);

        RootedValue error(cx, UndefinedValue());
        return PipeToShutdown(cx, state, error, false, PipeToState::Action_CloseDest);
    }

    if (state->shuttingDown())
        return PipeToMaybePerformPendingAction(cx, state);

    return PipeToStep(cx, state);
}

static bool
PipeToReadRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    state->clearReading();

    if (state->preventAbort())
    {
        if (!PipeToShutdownWithError(cx, state, args.get(0)))
            return false;
        return PipeToMaybePerformPendingAction(cx, state);
    }

    if (!PipeToShutdown(cx, state, args.get(0), true, PipeToState::Action_AbortDest))
        return false;
    return PipeToMaybePerformPendingAction(cx, state);
}

static bool
PipeToClosedRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    if (!PipeToStep(cx, state))
        return false;
    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE static bool
PipeToStep(JSContext* cx, Handle<PipeToState*> state)
{
    if (state->shuttingDown())
        return true;

    Rooted<ReadableStream*> source(cx, state->source());
    Rooted<WritableStream*> dest(cx, state->dest());

    // Errors propagate forward.
    if (source->errored()) {
        state->clearHasPendingChunk();
        RootedValue storedError(cx, source->getFixedSlot(StreamSlot_StoredError));
        if (state->preventAbort())
            return PipeToShutdownWithError(cx, state, storedError);
        return PipeToShutdown(cx, state, storedError, true, PipeToState::Action_AbortDest);
    }

    // Errors propagate backward.
    if (dest->errored()) {
        RootedValue storedError(cx, dest->getFixedSlot(WritableStreamSlot_StoredError));
        if (state->preventCancel())
            return PipeToShutdownWithError(cx, state, storedError);
        return PipeToShutdown(cx, state, storedError, true, PipeToState::Action_CancelSource);
    }

    // Closing propagates forward.
    if (source->closed()) {
        if (state->preventClose())
            return PipeToShutdown(cx, state);
        RootedValue error(cx, UndefinedValue());
        return PipeToShutdown(cx, state, error, false, PipeToState::Action_CloseDest);
    }

    // A closing/closed destination cancels the source.
    if (WritableStreamCloseQueuedOrInFlight(dest) || dest->closed()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WRITABLESTREAM_CLOSING_OR_CLOSED, "pipeTo");
        RootedValue error(cx);
        if (!GetAndClearException(cx, &error))
            return false;
        if (state->preventCancel())
            return PipeToShutdownWithError(cx, state, error);
        return PipeToShutdown(cx, state, error, true, PipeToState::Action_CancelSource);
    }

    if (state->reading())
        return true;

    state->setReading();
    Rooted<ReadableStreamDefaultReader*> reader(cx, state->reader());
    RootedObject readPromise(cx, ReadableStreamDefaultReader::read(cx, reader));
    if (!readPromise)
        return false;

    RootedObject onFulfilled(cx, NewHandler(cx, PipeToReadFulfilledHandler, state));
    if (!onFulfilled)
        return false;
    RootedObject onRejected(cx, NewHandler(cx, PipeToReadRejectedHandler, state));
    if (!onRejected)
        return false;

    return JS::AddPromiseReactions(cx, readPromise, onFulfilled, onRejected);
}

MOZ_MUST_USE static bool
PipeToAbort(JSContext* cx, Handle<PipeToState*> state)
{
    RootedValue signal(cx, state->signal());
    RootedValue error(cx, UndefinedValue());
    if (signal.isObject()) {
        if (!GetProperty(cx, signal, cx->names().reason, &error))
            return false;
    }

    JS::AutoObjectVector promises(cx);

    if (!state->preventAbort() && state->dest()->writable()) {
        Rooted<WritableStream*> dest(cx, state->dest());
        RootedObject abortPromise(cx, WritableStreamAbort(cx, dest, error));
        if (!abortPromise || !promises.append(abortPromise))
            return false;
    }

    if (!state->preventCancel() && state->source()->readable()) {
        Rooted<ReadableStream*> source(cx, state->source());
        RootedObject cancelPromise(cx, ReadableStream::cancel(cx, source, error));
        if (!cancelPromise || !promises.append(cancelPromise))
            return false;
    }

    RootedObject actionPromise(cx);
    if (promises.length() == 0) {
        actionPromise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
    } else {
        actionPromise = js::GetWaitForAllPromise(cx, promises);
    }
    if (!actionPromise)
        return false;

    if (state->shuttingDown())
        return true;
    state->setShuttingDown();
    return PipeToWaitForAction(cx, state, actionPromise, error, true);
}

static bool
PipeToAbortHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<PipeToState*> state(cx, TargetFromHandler<PipeToState>(args.callee()));
    if (!PipeToAbort(cx, state))
        return false;
    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE static bool
PipeToFollowSignal(JSContext* cx, Handle<PipeToState*> state, HandleValue signal)
{
    if (!signal.isObject())
        return true;

    RootedValue abortedVal(cx);
    if (!GetProperty(cx, signal, cx->names().aborted, &abortedVal))
        return false;

    RootedObject abortAlgorithm(cx, NewHandler(cx, PipeToAbortHandler, state));
    if (!abortAlgorithm)
        return false;
    state->setAbortAlgorithm(abortAlgorithm);

    if (ToBoolean(abortedVal))
        return PipeToAbort(cx, state);

    RootedValue addListener(cx);
    if (!GetProperty(cx, signal, cx->names().addEventListener, &addListener))
        return false;
    if (addListener.isUndefined())
        return true;

    RootedValue eventType(cx, StringValue(cx->names().abort));
    RootedValue handlerVal(cx, ObjectValue(*abortAlgorithm));
    RootedValue rval(cx);
    return Call(cx, addListener, signal, eventType, handlerVal, &rval);
}

MOZ_MUST_USE static JSObject*
ReadableStreamPipeTo(JSContext* cx, Handle<ReadableStream*> source, Handle<WritableStream*> dest,
                     bool preventClose, bool preventAbort, bool preventCancel,
                     HandleValue signal)
{
    RootedObject reader(cx, CreateReadableStreamDefaultReader(cx, source));
    if (!reader)
        return nullptr;

    RootedObject writer(cx, CreateWritableStreamDefaultWriter(cx, dest));
    if (!writer)
        return nullptr;

    SetStreamState(source, StreamState(source) | ReadableStream::Disturbed);

    Rooted<PipeToState*> state(cx);
    state = PipeToState::create(cx, source, dest, reader, writer, preventClose, preventAbort,
                                preventCancel, signal);
    if (!state)
        return nullptr;

    RootedObject onClosedRejected(cx, NewHandler(cx, PipeToClosedRejectedHandler, state));
    if (!onClosedRejected)
        return nullptr;

    RootedValue readerClosedVal(cx, state->reader()->getFixedSlot(ReaderSlot_ClosedPromise));
    RootedObject readerClosed(cx, &readerClosedVal.toObject());
    if (!JS::AddPromiseReactions(cx, readerClosed, nullptr, onClosedRejected))
        return nullptr;

    RootedObject onWriterClosedRejected(cx, NewHandler(cx, PipeToClosedRejectedHandler, state));
    if (!onWriterClosedRejected)
        return nullptr;

    RootedValue writerClosedVal(cx, state->writer()->getFixedSlot(WritableWriterSlot_ClosedPromise));
    RootedObject writerClosed(cx, &writerClosedVal.toObject());
    if (!JS::AddPromiseReactions(cx, writerClosed, nullptr, onWriterClosedRejected))
        return nullptr;

    if (!PipeToFollowSignal(cx, state, signal) ||
        (!state->shuttingDown() && !PipeToStep(cx, state))) {
        // Either step can fail after the listener is registered, and on this
        // path the promise is dropped rather than returned, so retract it
        // here. A second exception from the removal replaces the first; both
        // reject the call.
        (void)PipeToUnfollowSignal(cx, state);
        return nullptr;
    }

    return state->promise();
}

// Streams spec, 3.3.1. AcquireReadableStreamBYOBReader ( stream )
// Always inlined.

// Streams spec, 3.3.2. AcquireReadableStreamDefaultReader ( stream )
// Always inlined.

// Streams spec, 3.3.3. IsReadableStream ( x )
// Using is<T> instead.

// Streams spec, 3.3.4. IsReadableStreamDisturbed ( stream )
// Using stream->disturbed() instead.

// Streams spec, 3.3.5. IsReadableStreamLocked ( stream )
bool
ReadableStream::locked() const
{
    // Step 1: Assert: ! IsReadableStream(stream) is true (implicit).
    // Step 2: If stream.[[reader]] is undefined, return false.
    // Step 3: Return true.
    // Special-casing for streams with external sources. Those can be locked
    // explicitly via JSAPI, which is indicated by a controller flag.
    // IsReadableStreamLocked is called from the controller's constructor, at
    // which point we can't yet call ControllerFromStream(stream), but the
    // source also can't be locked yet.
    if (HasController(this) &&
        (ControllerFlags(ControllerFromStream(this)) & ControllerFlag_SourceLocked))
    {
        return true;
    }
    return HasReader(this);
}

static MOZ_MUST_USE bool
ReadableStreamDefaultControllerClose(JSContext* cx,
                                     Handle<ReadableStreamDefaultController*> controller);
static MOZ_MUST_USE bool
ReadableStreamDefaultControllerEnqueue(JSContext* cx,
                                       Handle<ReadableStreamDefaultController*> controller,
                                       HandleValue chunk);

static bool
TeeReaderReadHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TeeState*> teeState(cx, TargetFromHandler<TeeState>(args.callee()));
    HandleValue resultVal = args.get(0);

    // Step a: Assert: Type(result) is Object.
    RootedObject result(cx, &resultVal.toObject());

    // Step b: Let value be ? Get(result, "value").
    RootedValue value(cx);
    if (!GetPropertyPure(cx, result, NameToId(cx->names().value), value.address()))
        return false;

    // Step c: Let done be ? Get(result, "done").
    RootedValue doneVal(cx);
    if (!GetPropertyPure(cx, result, NameToId(cx->names().done), doneVal.address()))
        return false;

    // Step d: Assert: Type(done) is Boolean.
    bool done = doneVal.toBoolean();

    // Step e: If done is true and teeState.[[closedOrErrored]] is false,
    if (done && !teeState->closedOrErrored()) {
        // Step i: If teeState.[[canceled1]] is false,
        if (!teeState->canceled1()) {
            // Step 1: Perform ! ReadableStreamDefaultControllerClose(branch1).
            Rooted<ReadableStreamDefaultController*> branch1(cx, teeState->branch1());
            if (!ReadableStreamDefaultControllerClose(cx, branch1))
                return false;
        }

        // Step ii: If teeState.[[canceled2]] is false,
        if (!teeState->canceled2()) {
            // Step 1: Perform ! ReadableStreamDefaultControllerClose(branch1).
            Rooted<ReadableStreamDefaultController*> branch2(cx, teeState->branch2());
            if (!ReadableStreamDefaultControllerClose(cx, branch2))
                return false;
        }

        // Step iii: Set teeState.[[closedOrErrored]] to true.
        teeState->setClosedOrErrored();
    }

    // Step f: If teeState.[[closedOrErrored]] is true, return.
    if (teeState->closedOrErrored())
        return true;

    // Step g: Let value1 and value2 be value.
    RootedValue value1(cx, value);
    RootedValue value2(cx, value);

    // Step h: If teeState.[[canceled2]] is false and cloneForBranch2 is
    //         true, set value2 to
    //         ? StructuredDeserialize(StructuredSerialize(value2),
    //                                 the current Realm Record).
    // TODO: add StructuredClone() intrinsic.
    MOZ_ASSERT(!teeState->cloneForBranch2(), "tee(cloneForBranch2=true) should not be exposed");

    // Step i: If teeState.[[canceled1]] is false, perform
    //         ? ReadableStreamDefaultControllerEnqueue(branch1, value1).
    Rooted<ReadableStreamDefaultController*> controller(cx);
    if (!teeState->canceled1()) {
        controller = teeState->branch1();
        if (!ReadableStreamDefaultControllerEnqueue(cx, controller, value1))
            return false;
    }

    // Step j: If teeState.[[canceled2]] is false,
    //         perform ? ReadableStreamDefaultControllerEnqueue(branch2, value2).
    if (!teeState->canceled2()) {
        controller = teeState->branch2();
        if (!ReadableStreamDefaultControllerEnqueue(cx, controller, value2))
            return false;
    }

    args.rval().setUndefined();
    return true;
}

static MOZ_MUST_USE JSObject*
ReadableStreamTee_Pull(JSContext* cx, Handle<TeeState*> teeState,
                       Handle<ReadableStream*> branchStream)
{
    // Step 1: Let reader be F.[[reader]], branch1 be F.[[branch1]],
    //         branch2 be F.[[branch2]], teeState be F.[[teeState]], and
    //         cloneForBranch2 be F.[[cloneForBranch2]].

    // Step 2: Return the result of transforming
    //         ! ReadableStreamDefaultReaderRead(reader) by a fulfillment
    //         handler which takes the argument result and performs the
    //         following steps:
    Rooted<ReadableStreamDefaultReader*> reader(cx, teeState->reader());
    RootedObject readPromise(cx, ReadableStreamDefaultReader::read(cx, reader));
    if (!readPromise)
        return nullptr;

    RootedObject onFulfilled(cx, NewHandler(cx, TeeReaderReadHandler, teeState));
    if (!onFulfilled)
        return nullptr;

    return JS::CallOriginalPromiseThen(cx, readPromise, onFulfilled, nullptr);
}

static MOZ_MUST_USE JSObject*
ReadableStreamTee_Cancel(JSContext* cx, Handle<TeeState*> teeState,
                         Handle<ReadableStreamDefaultController*> branch, HandleValue reason)
{
    // Step 1: Let stream be F.[[stream]] and teeState be F.[[teeState]].
    Rooted<ReadableStream*> stream(cx, teeState->stream());

    bool bothBranchesCanceled = false;

    // Step 2: Set teeState.[[canceled1]] to true.
    // Step 3: Set teeState.[[reason1]] to reason.
    if (ControllerFlags(branch) & ControllerFlag_TeeBranch1) {
        teeState->setCanceled1(reason);
        bothBranchesCanceled = teeState->canceled2();
    } else {
        MOZ_ASSERT(ControllerFlags(branch) & ControllerFlag_TeeBranch2);
        teeState->setCanceled2(reason);
        bothBranchesCanceled = teeState->canceled1();
    }

    // Step 4: If teeState.[[canceled1]] is true,
    // Step 4: If teeState.[[canceled2]] is true,
    if (bothBranchesCanceled) {
        // Step a: Let compositeReason be
        //         ! CreateArrayFromList(« teeState.[[reason1]], teeState.[[reason2]] »).
        RootedNativeObject compositeReason(cx, NewDenseFullyAllocatedArray(cx, 2));
        if (!compositeReason)
            return nullptr;

        compositeReason->setDenseInitializedLength(2);
        compositeReason->initDenseElement(0, teeState->reason1());
        compositeReason->initDenseElement(1, teeState->reason2());
        RootedValue compositeReasonVal(cx, ObjectValue(*compositeReason));

        Rooted<PromiseObject*> promise(cx, teeState->promise());

        // Step b: Let cancelResult be ! ReadableStreamCancel(stream, compositeReason).
        RootedObject cancelResult(cx, ReadableStream::cancel(cx, stream, compositeReasonVal));
        if (!cancelResult) {
            if (!RejectPromiseWithPendingError(cx, promise))
                return nullptr;
        } else {
            // Step c: Resolve teeState.[[promise]] with cancelResult.
            RootedValue resultVal(cx, ObjectValue(*cancelResult));
            if (!PromiseObject::resolve(cx, promise, resultVal))
                return nullptr;
        }
    }

    // Step 5: Return teeState.[[promise]].
    return teeState->promise();
}

static MOZ_MUST_USE bool
ReadableStreamControllerError(JSContext* cx, HandleNativeObject controller, HandleValue e);

// Streams spec, 3.3.6. step 21:
// Upon rejection of reader.[[closedPromise]] with reason r,
static bool
TeeReaderClosedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TeeState*> teeState(cx, TargetFromHandler<TeeState>(args.callee()));
    HandleValue reason = args.get(0);

    // Step a: If teeState.[[closedOrErrored]] is false, then:
    if (!teeState->closedOrErrored()) {
        // Step a.i: Perform ! ReadableStreamDefaultControllerError(pull.[[branch1]], r).
        Rooted<ReadableStreamDefaultController*> branch1(cx, teeState->branch1());
        if (!ReadableStreamControllerError(cx, branch1, reason))
            return false;

        // Step a.ii: Perform ! ReadableStreamDefaultControllerError(pull.[[branch2]], r).
        Rooted<ReadableStreamDefaultController*> branch2(cx, teeState->branch2());
        if (!ReadableStreamControllerError(cx, branch2, reason))
            return false;

        // Step a.iii: Set teeState.[[closedOrErrored]] to true.
        teeState->setClosedOrErrored();
    }

    return true;
}

// Streams spec, 3.3.6. ReadableStreamTee ( stream, cloneForBranch2 )
static MOZ_MUST_USE bool
ReadableStreamTee(JSContext* cx, Handle<ReadableStream*> stream, bool cloneForBranch2,
                  MutableHandle<ReadableStream*> branch1Stream,
                  MutableHandle<ReadableStream*> branch2Stream)
{
    // Step 1: Assert: ! IsReadableStream(stream) is true (implicit).
    // Step 2: Assert: Type(cloneForBranch2) is Boolean (implicit).

    // Step 3: Let reader be ? AcquireReadableStreamDefaultReader(stream).
    Rooted<ReadableStreamDefaultReader*> reader(cx, CreateReadableStreamDefaultReader(cx, stream));
    if (!reader)
        return false;

    // Step 4: Let teeState be Record {[[closedOrErrored]]: false,
    //                                 [[canceled1]]: false,
    //                                 [[canceled2]]: false,
    //                                 [[reason1]]: undefined,
    //                                 [[reason2]]: undefined,
    //                                 [[promise]]: a new promise}.
    Rooted<TeeState*> teeState(cx, TeeState::create(cx, stream));
    if (!teeState)
        return false;

    // Steps 5-10 omitted because our implementation works differently.

    // Step 5: Let pull be a new ReadableStreamTee pull function.
    // Step 6: Set pull.[[reader]] to reader, pull.[[teeState]] to teeState, and
    //         pull.[[cloneForBranch2]] to cloneForBranch2.
    // Step 7: Let cancel1 be a new ReadableStreamTee branch 1 cancel function.
    // Step 8: Set cancel1.[[stream]] to stream and cancel1.[[teeState]] to
    //         teeState.

    // Step 9: Let cancel2 be a new ReadableStreamTee branch 2 cancel function.
    // Step 10: Set cancel2.[[stream]] to stream and cancel2.[[teeState]] to
    //          teeState.

    // Step 11: Let underlyingSource1 be ! ObjectCreate(%ObjectPrototype%).
    // Step 12: Perform ! CreateDataProperty(underlyingSource1, "pull", pull).
    // Step 13: Perform ! CreateDataProperty(underlyingSource1, "cancel", cancel1).

    // Step 14: Let branch1Stream be ! Construct(ReadableStream, underlyingSource1).
    RootedValue hwmValue(cx, NumberValue(1));
    RootedValue underlyingSource(cx, ObjectValue(*teeState));
    branch1Stream.set(ReadableStream::createDefaultStream(cx, underlyingSource,
                                                          UndefinedHandleValue,
                                                          hwmValue));
    if (!branch1Stream)
        return false;

    Rooted<ReadableStreamDefaultController*> branch1(cx);
    branch1 = &ControllerFromStream(branch1Stream)->as<ReadableStreamDefaultController>();
    AddControllerFlags(branch1, ControllerFlag_TeeBranch | ControllerFlag_TeeBranch1);
    teeState->setBranch1(branch1);

    // Step 15: Let underlyingSource2 be ! ObjectCreate(%ObjectPrototype%).
    // Step 16: Perform ! CreateDataProperty(underlyingSource2, "pull", pull).
    // Step 17: Perform ! CreateDataProperty(underlyingSource2, "cancel", cancel2).

    // Step 18: Let branch2Stream be ! Construct(ReadableStream, underlyingSource2).
    branch2Stream.set(ReadableStream::createDefaultStream(cx, underlyingSource,
                                                          UndefinedHandleValue,
                                                          hwmValue));
    if (!branch2Stream)
        return false;

    Rooted<ReadableStreamDefaultController*> branch2(cx);
    branch2 = &ControllerFromStream(branch2Stream)->as<ReadableStreamDefaultController>();
    AddControllerFlags(branch2, ControllerFlag_TeeBranch | ControllerFlag_TeeBranch2);
    teeState->setBranch2(branch2);

    // Step 19: Set pull.[[branch1]] to branch1Stream.[[readableStreamController]].
    // Step 20: Set pull.[[branch2]] to branch2Stream.[[readableStreamController]].

    // Step 21: Upon rejection of reader.[[closedPromise]] with reason r,
    RootedObject closedPromise(cx, &reader->getFixedSlot(ReaderSlot_ClosedPromise).toObject());

    RootedObject onRejected(cx, NewHandler(cx, TeeReaderClosedHandler, teeState));
    if (!onRejected)
        return false;

    if (!JS::AddPromiseReactions(cx, closedPromise, nullptr, onRejected))
        return false;

    // Step 22: Return « branch1, branch2 ».
    return true;
}

// Streams spec, 3.4.1. ReadableStreamAddReadIntoRequest ( stream )
static MOZ_MUST_USE PromiseObject*
ReadableStreamAddReadIntoRequest(JSContext* cx, Handle<ReadableStream*> stream)
{
    // Step 1: MOZ_ASSERT: ! IsReadableStreamBYOBReader(stream.[[reader]]) is true.
    RootedValue val(cx, stream->getFixedSlot(StreamSlot_Reader));
    RootedNativeObject reader(cx, &val.toObject().as<ReadableStreamBYOBReader>());

    // Step 2: MOZ_ASSERT: stream.[[state]] is "readable" or "closed".
    MOZ_ASSERT(stream->readable() || stream->closed());

    // Step 3: Let promise be a new promise.
    Rooted<PromiseObject*> promise(cx, PromiseObject::createSkippingExecutor(cx));
    if (!promise)
        return nullptr;

    // Step 4: Let readIntoRequest be Record {[[promise]]: promise}.
    // Step 5: Append readIntoRequest as the last element of stream.[[reader]].[[readIntoRequests]].
    val = reader->getFixedSlot(ReaderSlot_Requests);
    RootedNativeObject readIntoRequests(cx, &val.toObject().as<NativeObject>());
    // Since [[promise]] is the Record's only field, we store it directly.
    val = ObjectValue(*promise);
    if (!AppendToList(cx, readIntoRequests, val))
        return nullptr;

    // Step 6: Return promise.
    return promise;
}

// Streams spec, 3.4.2. ReadableStreamAddReadRequest ( stream )
static MOZ_MUST_USE PromiseObject*
ReadableStreamAddReadRequest(JSContext* cx, Handle<ReadableStream*> stream)
{
  MOZ_ASSERT(stream->is<ReadableStream>());

  // Step 1: Assert: ! IsReadableStreamDefaultReader(stream.[[reader]]) is true.
  RootedNativeObject reader(cx, ReaderFromStream(stream));

  // Step 2: Assert: stream.[[state]] is "readable".
  MOZ_ASSERT(stream->readable());

  // Step 3: Let promise be a new promise.
  Rooted<PromiseObject*> promise(cx, PromiseObject::createSkippingExecutor(cx));
  if (!promise)
      return nullptr;

  // Step 4: Let readRequest be Record {[[promise]]: promise}.
  // Step 5: Append readRequest as the last element of stream.[[reader]].[[readRequests]].
  RootedValue val(cx, reader->getFixedSlot(ReaderSlot_Requests));
  RootedNativeObject readRequests(cx, &val.toObject().as<NativeObject>());

  // Since [[promise]] is the Record's only field, we store it directly.
  val = ObjectValue(*promise);
  if (!AppendToList(cx, readRequests, val))
      return nullptr;

  // Step 6: Return promise.
  return promise;
}

static MOZ_MUST_USE JSObject*
ReadableStreamControllerCancelSteps(JSContext* cx,
                                    HandleNativeObject controller, HandleValue reason);

// Used for transforming the result of promise fulfillment/rejection.
static bool
ReturnUndefined(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE bool
ReadableStreamCloseInternal(JSContext* cx, Handle<ReadableStream*> stream);

// Streams spec, 3.4.3. ReadableStreamCancel ( stream, reason )
/* static */ MOZ_MUST_USE JSObject*
ReadableStream::cancel(JSContext* cx, Handle<ReadableStream*> stream, HandleValue reason)
{
    // Step 1: Set stream.[[disturbed]] to true.
    uint32_t state = StreamState(stream) | ReadableStream::Disturbed;
    SetStreamState(stream, state);

    // Step 2: If stream.[[state]] is "closed", return a new promise resolved
    //         with undefined.
    if (stream->closed())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    // Step 3: If stream.[[state]] is "errored", return a new promise rejected
    //         with stream.[[storedError]].
    if (stream->errored()) {
        RootedValue storedError(cx, stream->getFixedSlot(StreamSlot_StoredError));
        return PromiseObject::unforgeableReject(cx, storedError);
    }

    // Step 4: Perform ! ReadableStreamClose(stream).
    if (!ReadableStreamCloseInternal(cx, stream))
        return nullptr;

    // Step 5: Let sourceCancelPromise be
    //         ! stream.[[readableStreamController]].[[CancelSteps]](reason).
    RootedNativeObject controller(cx, ControllerFromStream(stream));
    RootedObject sourceCancelPromise(cx);
    sourceCancelPromise = ReadableStreamControllerCancelSteps(cx, controller, reason);
    if (!sourceCancelPromise)
        return nullptr;

    // Step 6: Return the result of transforming sourceCancelPromise by a
    //         fulfillment handler that returns undefined.
    RootedAtom funName(cx, cx->names().empty);
    RootedFunction returnUndefined(cx, NewNativeFunction(cx, ReturnUndefined, 0, funName));
    if (!returnUndefined)
        return nullptr;
    return JS::CallOriginalPromiseThen(cx, sourceCancelPromise, returnUndefined, nullptr);
}

MOZ_MUST_USE static bool
ReadableByteStreamControllerCommitPullIntoDescriptor(
  JSContext* cx, Handle<ReadableStream*> stream,
  Handle<PullIntoDescriptor*> pullIntoDescriptor);

// Streams spec, 3.4.4. ReadableStreamClose ( stream )
MOZ_MUST_USE bool
ReadableStreamCloseInternal(JSContext* cx, Handle<ReadableStream*> stream)
{
  // Step 1: Assert: stream.[[state]] is "readable".
  MOZ_ASSERT(stream->readable());

  uint32_t state = StreamState(stream);
  // Step 2: Set stream.[[state]] to "closed".
  SetStreamState(stream, (state & ReadableStream::Disturbed) | ReadableStream::Closed);

  // Step 3: Let reader be stream.[[reader]].
  RootedValue val(cx, stream->getFixedSlot(StreamSlot_Reader));

  // Step 4: If reader is undefined, return.
  if (val.isUndefined())
      return true;

  // Step 5: If ! IsReadableStreamDefaultReader(reader) is true,
  RootedNativeObject reader(cx, &val.toObject().as<NativeObject>());
  if (reader->is<ReadableStreamDefaultReader>()) {
      // Step a: Repeat for each readRequest that is an element of
      //         reader.[[readRequests]],
      val = reader->getFixedSlot(ReaderSlot_Requests);
      if (!val.isUndefined()) {
          RootedNativeObject readRequests(cx, &val.toObject().as<NativeObject>());
          uint32_t len = readRequests->getDenseInitializedLength();
          RootedObject readRequest(cx);
          RootedObject resultObj(cx);
          RootedValue resultVal(cx);
          for (uint32_t i = 0; i < len; i++) {
              // Step i: Resolve readRequest.[[promise]] with
              //         ! CreateIterResultObject(undefined, true).
              readRequest = &readRequests->getDenseElement(i).toObject();
              resultObj = CreateIterResultObject(cx, UndefinedHandleValue, true);
              if (!resultObj)
                  return false;
              resultVal = ObjectValue(*resultObj);
              if (!ResolvePromise(cx, readRequest, resultVal))
                  return false;
          }

          // Step b: Set reader.[[readRequests]] to an empty List. Keep this an
          // actual List rather than undefined: both ReadableStreamErrorInternal
          // and ReadableStreamGetNumReadRequests assume an object here.
          if (!SetNewList(cx, reader, ReaderSlot_Requests))
              return false;
      }
  } else if (reader->is<ReadableStreamBYOBReader>()) {
      // Step 5 only covers default readers. The spec settles BYOB readers'
      // pending pull-intos through the controller, but external sources
      // (fetch) close the stream directly and never run the queue machinery,
      // so commit every outstanding pull-into here: each pending read()
      // then settles with an empty view and done:true instead of hanging.
      RootedNativeObject controller(cx, ControllerFromStream(stream));
      if (controller->is<ReadableByteStreamController>()) {
          RootedValue pendingVal(cx,
            controller->getFixedSlot(ByteControllerSlot_PendingPullIntos));
          RootedNativeObject pendingPullIntos(cx,
            &pendingVal.toObject().as<NativeObject>());
          Rooted<PullIntoDescriptor*> pullIntoDescriptor(cx);
          while (pendingPullIntos->getDenseInitializedLength() != 0) {
              pullIntoDescriptor =
                ShiftFromList<PullIntoDescriptor>(cx, pendingPullIntos);
              if (!pullIntoDescriptor)
                  return false;
              if (!ReadableByteStreamControllerCommitPullIntoDescriptor(
                      cx, stream, pullIntoDescriptor))
                  return false;
          }
      }
  }

  // Step 6: Resolve reader.[[closedPromise]] with undefined.
  // Step 7: Return (implicit).
  RootedObject closedPromise(cx, &reader->getFixedSlot(ReaderSlot_ClosedPromise).toObject());
  if (!ResolvePromise(cx, closedPromise, UndefinedHandleValue))
      return false;

  if (stream->mode() == JS::ReadableStreamMode::ExternalSource &&
      cx->runtime()->readableStreamClosedCallback)
  {
      NativeObject* controller = ControllerFromStream(stream);
      void* source = controller->getFixedSlot(ControllerSlot_UnderlyingSource).toPrivate();
      cx->runtime()->readableStreamClosedCallback(cx, stream, source, stream->embeddingFlags());
  }

  return true;
}

// Streams spec, 3.4.5. ReadableStreamError ( stream, e )
MOZ_MUST_USE bool
ReadableStreamErrorInternal(JSContext* cx, Handle<ReadableStream*> stream, HandleValue e)
{
    // Step 1: Assert: ! IsReadableStream(stream) is true (implicit).

    // Step 2: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // Step 3: Set stream.[[state]] to "errored".
    uint32_t state = StreamState(stream);
    SetStreamState(stream, (state & ReadableStream::Disturbed) | ReadableStream::Errored);

    // Step 4: Set stream.[[storedError]] to e.
    stream->setFixedSlot(StreamSlot_StoredError, e);

    // Step 5: Let reader be stream.[[reader]].
    RootedValue val(cx, stream->getFixedSlot(StreamSlot_Reader));

    // Step 6: If reader is undefined, return.
    if (val.isUndefined())
        return true;
    RootedNativeObject reader(cx, &val.toObject().as<NativeObject>());

    // Steps 7,8: (Identical in our implementation.)
    // Step a: Repeat for each readRequest that is an element of
    //         reader.[[readRequests]],
    val = reader->getFixedSlot(ReaderSlot_Requests);
    if (val.isObject()) {
        RootedNativeObject readRequests(cx, &val.toObject().as<NativeObject>());
        Rooted<PromiseObject*> readRequest(cx);
        uint32_t len = readRequests->getDenseInitializedLength();
        for (uint32_t i = 0; i < len; i++) {
            // Step i: Reject readRequest.[[promise]] with e.
            val = readRequests->getDenseElement(i);
            readRequest = &val.toObject().as<PromiseObject>();
            if (!PromiseObject::reject(cx, readRequest, e))
                return false;
        }
    }

    // Step b: Set reader.[[readRequests]] to a new empty List.
    if (!SetNewList(cx, reader, ReaderSlot_Requests))
        return false;

    // Step 9: Reject reader.[[closedPromise]] with e.
    val = reader->getFixedSlot(ReaderSlot_ClosedPromise);
    Rooted<PromiseObject*> closedPromise(cx, &val.toObject().as<PromiseObject>());
    if (!PromiseObject::reject(cx, closedPromise, e))
        return false;
    // Step 10: Set reader.[[closedPromise]].[[PromiseIsHandled]] to true.
    MarkPromiseAsHandled(closedPromise);

    if (stream->mode() == JS::ReadableStreamMode::ExternalSource &&
        cx->runtime()->readableStreamErroredCallback)
    {
        NativeObject* controller = ControllerFromStream(stream);
        void* source = controller->getFixedSlot(ControllerSlot_UnderlyingSource).toPrivate();
        cx->runtime()->readableStreamErroredCallback(cx, stream, source,
                                                     stream->embeddingFlags(), e);
    }

    return true;
}

// Streams spec, 3.4.6. ReadableStreamFulfillReadIntoRequest( stream, chunk, done )
// Streams spec, 3.4.7. ReadableStreamFulfillReadRequest ( stream, chunk, done )
// These two spec functions are identical in our implementation.
static MOZ_MUST_USE bool
ReadableStreamFulfillReadOrReadIntoRequest(JSContext* cx, Handle<ReadableStream*> stream,
                                           HandleValue chunk, bool done)
{
    // Step 1: Let reader be stream.[[reader]].
    RootedValue val(cx, stream->getFixedSlot(StreamSlot_Reader));
    RootedNativeObject reader(cx, &val.toObject().as<NativeObject>());

    // Step 2: Let readIntoRequest be the first element of
    //         reader.[[readIntoRequests]].
    // Step 3: Remove readIntoRequest from reader.[[readIntoRequests]], shifting
    //         all other elements downward (so that the second becomes the first,
    //         and so on).
    val = reader->getFixedSlot(ReaderSlot_Requests);
    RootedNativeObject readIntoRequests(cx, &val.toObject().as<NativeObject>());
    Rooted<PromiseObject*> readIntoRequest(cx);
    readIntoRequest = ShiftFromList<PromiseObject>(cx, readIntoRequests);
    MOZ_ASSERT(readIntoRequest);

    // Step 4: Resolve readIntoRequest.[[promise]] with
    //         ! CreateIterResultObject(chunk, done).
    RootedObject iterResult(cx, CreateIterResultObject(cx, chunk, done));
    if (!iterResult)
        return false;
    val = ObjectValue(*iterResult);
    return PromiseObject::resolve(cx, readIntoRequest, val);
}

// Streams spec, 3.4.8. ReadableStreamGetNumReadIntoRequests ( stream )
// Streams spec, 3.4.9. ReadableStreamGetNumReadRequests ( stream )
// (Identical implementation.)
static uint32_t
ReadableStreamGetNumReadRequests(ReadableStream* stream)
{
    // Step 1: Return the number of elements in
    //         stream.[[reader]].[[readRequests]].
    if (!HasReader(stream))
        return 0;
    NativeObject* reader = ReaderFromStream(stream);
    Value readRequests = reader->getFixedSlot(ReaderSlot_Requests);
    if (!readRequests.isObject())
        return 0;
    return readRequests.toObject().as<NativeObject>().getDenseInitializedLength();
}

// Stream spec 3.4.10. ReadableStreamHasBYOBReader ( stream )
static MOZ_MUST_USE bool
ReadableStreamHasBYOBReader(ReadableStream* stream)
{
    // Step 1: Let reader be stream.[[reader]].
    // Step 2: If reader is undefined, return false.
    // Step 3: If ! IsReadableStreamBYOBReader(reader) is false, return false.
    // Step 4: Return true.
    Value reader = stream->getFixedSlot(StreamSlot_Reader);
    return reader.isObject() && reader.toObject().is<ReadableStreamBYOBReader>();
}

// Streap spec 3.4.11. ReadableStreamHasDefaultReader ( stream )
static MOZ_MUST_USE bool
ReadableStreamHasDefaultReader(ReadableStream* stream)
{
    // Step 1: Let reader be stream.[[reader]].
    // Step 2: If reader is undefined, return false.
    // Step 3: If ! ReadableStreamDefaultReader(reader) is false, return false.
    // Step 4: Return true.
    Value reader = stream->getFixedSlot(StreamSlot_Reader);
    return reader.isObject() && reader.toObject().is<ReadableStreamDefaultReader>();
}

static MOZ_MUST_USE bool
ReadableStreamReaderGenericInitialize(JSContext* cx,
                                      HandleNativeObject reader,
                                      Handle<ReadableStream*> stream);

// Stream spec, 3.5.3. new ReadableStreamDefaultReader ( stream )
// Steps 2-4.
static MOZ_MUST_USE ReadableStreamDefaultReader*
CreateReadableStreamDefaultReader(JSContext* cx, Handle<ReadableStream*> stream,
                                  HandleObject protoArg)
{
    RootedObject proto(cx, protoArg);
    if (!proto) {
        if (!GetBuiltinPrototype(cx, JSProto_ReadableStreamDefaultReader, &proto))
            return nullptr;
    }

    Rooted<ReadableStreamDefaultReader*> reader(cx);
    reader = NewObjectWithClassProto<ReadableStreamDefaultReader>(cx, proto);
    if (!reader)
        return nullptr;

    // Step 2: If ! IsReadableStreamLocked(stream) is true, throw a TypeError
    //         exception.
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAM_LOCKED);
        return nullptr;
    }

    // Step 3: Perform ! ReadableStreamReaderGenericInitialize(this, stream).
    if (!ReadableStreamReaderGenericInitialize(cx, reader, stream))
        return nullptr;

    // Step 4: Set this.[[readRequests]] to a new empty List.
    if (!SetNewList(cx, reader, ReaderSlot_Requests))
        return nullptr;

    return reader;
}

// Stream spec, 3.5.3. new ReadableStreamDefaultReader ( stream )
bool
ReadableStreamDefaultReader::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    if (!ThrowIfNotConstructing(cx, args, "ReadableStreamDefaultReader"))
        return false;

    // Step 1: If ! IsReadableStream(stream) is false, throw a TypeError exception.
    if (!Is<ReadableStream>(args.get(0))) {
        ReportArgTypeError(cx, "ReadableStreamDefaultReader", "ReadableStream",
                           args.get(0));
        return false;
    }

    Rooted<ReadableStream*> stream(cx, &args.get(0).toObject().as<ReadableStream>());

    RootedObject newTarget(cx, &args.newTarget().toObject());
    RootedObject proto(cx);
    if (!GetPrototypeFromConstructor(cx, newTarget, &proto))
        return false;

    RootedObject reader(cx, CreateReadableStreamDefaultReader(cx, stream, proto));
    if (!reader)
        return false;

    args.rval().setObject(*reader);
    return true;
}

// Streams spec, 3.5.4.1 get closed
static MOZ_MUST_USE bool
ReadableStreamDefaultReader_closed(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: If ! IsReadableStreamDefaultReader(this) is false, return a promise
    //         rejected with a TypeError exception.
    if (!Is<ReadableStreamDefaultReader>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamDefaultReader", "get closed");

    // Step 2: Return this.[[closedPromise]].
    NativeObject* reader = &args.thisv().toObject().as<NativeObject>();
    args.rval().set(reader->getFixedSlot(ReaderSlot_ClosedPromise));
    return true;
}

static MOZ_MUST_USE JSObject*
ReadableStreamReaderGenericCancel(JSContext* cx, HandleNativeObject reader, HandleValue reason);

// Streams spec, 3.5.4.2. cancel ( reason )
static MOZ_MUST_USE bool
ReadableStreamDefaultReader_cancel(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: If ! IsReadableStreamDefaultReader(this) is false, return a promise
    //         rejected with a TypeError exception.
    if (!Is<ReadableStreamDefaultReader>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamDefaultReader", "cancel");

    // Step 2: If this.[[ownerReadableStream]] is undefined, return a promise
    //         rejected with a TypeError exception.
    RootedNativeObject reader(cx, &args.thisv().toObject().as<NativeObject>());
    if (!ReaderHasStream(reader)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMREADER_NOT_OWNED, "cancel");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    // Step 3: Return ! ReadableStreamReaderGenericCancel(this, reason).
    JSObject* cancelPromise = ReadableStreamReaderGenericCancel(cx, reader, args.get(0));
    if (!cancelPromise)
        return false;
    args.rval().setObject(*cancelPromise);
    return true;
}

// Streams spec, 3.5.4.3 read ( )
static MOZ_MUST_USE bool
ReadableStreamDefaultReader_read(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: If ! IsReadableStreamDefaultReader(this) is false, return a promise
    //         rejected with a TypeError exception.
    if (!Is<ReadableStreamDefaultReader>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamDefaultReader", "read");

    // Step 2: If this.[[ownerReadableStream]] is undefined, return a promise
    //         rejected with a TypeError exception.
    Rooted<ReadableStreamDefaultReader*> reader(cx);
    reader = &args.thisv().toObject().as<ReadableStreamDefaultReader>();
    if (!ReaderHasStream(reader)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMREADER_NOT_OWNED, "read");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    // Step 3: Return ! ReadableStreamDefaultReaderRead(this).
    JSObject* readPromise = ReadableStreamDefaultReader::read(cx, reader);
    if (!readPromise)
        return false;
    args.rval().setObject(*readPromise);
    return true;
}

static MOZ_MUST_USE bool
ReadableStreamReaderGenericRelease(JSContext* cx, HandleNativeObject reader);

// Streams spec, 3.5.4.4. releaseLock ( )
static MOZ_MUST_USE bool
ReadableStreamDefaultReader_releaseLock_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStreamDefaultReader*> reader(cx);
    reader = &args.thisv().toObject().as<ReadableStreamDefaultReader>();

    // Step 2: If this.[[ownerReadableStream]] is undefined, return.
    if (!ReaderHasStream(reader)) {
        args.rval().setUndefined();
        return true;
    }

    // Step 3: If this.[[readRequests]] is not empty, throw a TypeError exception.
    Value val = reader->getFixedSlot(ReaderSlot_Requests);
    if (!val.isUndefined()) {
        NativeObject* readRequests = &val.toObject().as<NativeObject>();
        uint32_t len = readRequests->getDenseInitializedLength();
        if (len != 0) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_READABLESTREAMREADER_NOT_EMPTY,
                                      "releaseLock");
            return false;
        }
    }

    // Step 4: Perform ! ReadableStreamReaderGenericRelease(this).
    return ReadableStreamReaderGenericRelease(cx, reader);
}

static bool
ReadableStreamDefaultReader_releaseLock(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamDefaultReader(this) is false,
    //         throw a TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamDefaultReader>,
                                ReadableStreamDefaultReader_releaseLock_impl>(cx, args);
}

static const JSFunctionSpec ReadableStreamDefaultReader_methods[] = {
    JS_FN("cancel",         ReadableStreamDefaultReader_cancel,         1, 0),
    JS_FN("read",           ReadableStreamDefaultReader_read,           0, 0),
    JS_FN("releaseLock",    ReadableStreamDefaultReader_releaseLock,    0, 0),
    JS_FS_END
};

static const JSPropertySpec ReadableStreamDefaultReader_properties[] = {
    JS_PSG("closed", ReadableStreamDefaultReader_closed, 0),
    JS_PS_END
};

CLASS_SPEC(ReadableStreamDefaultReader, 1, ReaderSlotCount, 0, 0, JS_NULL_CLASS_OPS);


// Streams spec, 3.6.3 new ReadableStreamBYOBReader ( stream )
// Steps 2-5.
static MOZ_MUST_USE ReadableStreamBYOBReader*
CreateReadableStreamBYOBReader(JSContext* cx, Handle<ReadableStream*> stream,
                               HandleObject protoArg)
{
    RootedObject proto(cx, protoArg);
    if (!proto) {
        if (!GetBuiltinPrototype(cx, JSProto_ReadableStreamBYOBReader, &proto))
            return nullptr;
    }

    // Step 2: If ! IsReadableByteStreamController(stream.[[readableStreamController]])
    //         is false, throw a TypeError exception.
    if (!ControllerFromStream(stream)->is<ReadableByteStreamController>()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAM_NOT_BYTE_STREAM_CONTROLLER,
                                  "ReadableStream.getReader('byob')");
        return nullptr;
    }

    // Step 3: If ! IsReadableStreamLocked(stream) is true, throw a TypeError
    //         exception.
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_READABLESTREAM_LOCKED);
        return nullptr;
    }

    Rooted<ReadableStreamBYOBReader*> reader(cx);
    reader = NewObjectWithClassProto<ReadableStreamBYOBReader>(cx, proto);
    if (!reader)
        return nullptr;

    // Step 4: Perform ! ReadableStreamReaderGenericInitialize(this, stream).
    if (!ReadableStreamReaderGenericInitialize(cx, reader, stream))
        return nullptr;

    // Step 5: Set this.[[readIntoRequests]] to a new empty List.
    if (!SetNewList(cx, reader, ReaderSlot_Requests))
        return nullptr;

    return reader;
}

// Streams spec, 3.6.3 new ReadableStreamBYOBReader ( stream )
bool
ReadableStreamBYOBReader::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    if (!ThrowIfNotConstructing(cx, args, "ReadableStreamBYOBReader"))
        return false;

    // Step 1: If ! IsReadableStream(stream) is false, throw a TypeError exception.
    if (!Is<ReadableStream>(args.get(0))) {
        ReportArgTypeError(cx, "ReadableStreamBYOBReader", "ReadableStream", args.get(0));
        return false;
    }

    Rooted<ReadableStream*> stream(cx, &args.get(0).toObject().as<ReadableStream>());
    RootedObject newTarget(cx, &args.newTarget().toObject());
    RootedObject proto(cx);
    if (!GetPrototypeFromConstructor(cx, newTarget, &proto))
        return false;

    RootedObject reader(cx, CreateReadableStreamBYOBReader(cx, stream, proto));
    if (!reader)
        return false;

    args.rval().setObject(*reader);
    return true;
}

// Streams spec, 3.6.4.1 get closed
static MOZ_MUST_USE bool
ReadableStreamBYOBReader_closed(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: If ! IsReadableStreamBYOBReader(this) is false, return a promise
    //         rejected with a TypeError exception.
    if (!Is<ReadableStreamBYOBReader>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamBYOBReader", "get closed");

    // Step 2: Return this.[[closedPromise]].
    NativeObject* reader = &args.thisv().toObject().as<NativeObject>();
    args.rval().set(reader->getFixedSlot(ReaderSlot_ClosedPromise));
    return true;
}

// Streams spec, 3.6.4.2. cancel ( reason )
static MOZ_MUST_USE bool
ReadableStreamBYOBReader_cancel(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: If ! IsReadableStreamBYOBReader(this) is false, return a promise
    //         rejected with a TypeError exception.
    if (!Is<ReadableStreamBYOBReader>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamBYOBReader", "cancel");

    // Step 2: If this.[[ownerReadableStream]] is undefined, return a promise
    //         rejected with a TypeError exception.
    RootedNativeObject reader(cx, &args.thisv().toObject().as<NativeObject>());
    if (!ReaderHasStream(reader)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMREADER_NOT_OWNED, "cancel");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    // Step 3: Return ! ReadableStreamReaderGenericCancel(this, reason).
    JSObject* cancelPromise = ReadableStreamReaderGenericCancel(cx, reader, args.get(0));
    if (!cancelPromise)
        return false;
    args.rval().setObject(*cancelPromise);
    return true;
}

// Streams spec, 3.6.4.3 read ( )
static MOZ_MUST_USE bool
ReadableStreamBYOBReader_read(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    HandleValue viewVal = args.get(0);

    // Step 1: If ! IsReadableStreamBYOBReader(this) is false, return a promise
    //         rejected with a TypeError exception.
    if (!Is<ReadableStreamBYOBReader>(args.thisv()))
        return RejectNonGenericMethod(cx, args, "ReadableStreamBYOBReader", "read");

    // Step 2: If this.[[ownerReadableStream]] is undefined, return a promise
    //         rejected with a TypeError exception.
    Rooted<ReadableStreamBYOBReader*> reader(cx);
    reader = &args.thisv().toObject().as<ReadableStreamBYOBReader>();
    if (!ReaderHasStream(reader)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMREADER_NOT_OWNED, "read");
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    // Step 3: If Type(view) is not Object, return a promise rejected with a
    //         TypeError exception.
    // Step 4: If view does not have a [[ViewedArrayBuffer]] internal slot,
    //         return a promise rejected with a TypeError exception.
    if (!Is<ArrayBufferViewObject>(viewVal)) {
        ReportArgTypeError(cx, "ReadableStreamBYOBReader.read", "Typed Array", viewVal);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    Rooted<ArrayBufferViewObject*> view(cx, &viewVal.toObject().as<ArrayBufferViewObject>());

    // Step 5: If view.[[ByteLength]] is 0, return a promise rejected with a
    //         TypeError exception.
    // Note: It's ok to use the length in number of elements here because all we
    // want to know is whether it's < 0.
    if (JS_GetArrayBufferViewByteLength(view) == 0) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMBYOBREADER_READ_EMPTY_VIEW);
        return ReturnPromiseRejectedWithPendingError(cx, args);
    }

    // Step 6: Return ! ReadableStreamBYOBReaderRead(this, view).
    JSObject* readPromise = ReadableStreamBYOBReader::read(cx, reader, view);
    if (!readPromise)
        return false;
    args.rval().setObject(*readPromise);
    return true;
}

static MOZ_MUST_USE bool
ReadableStreamReaderGenericRelease(JSContext* cx, HandleNativeObject reader);

// Streams spec, 3.6.4.4. releaseLock ( )
static MOZ_MUST_USE bool
ReadableStreamBYOBReader_releaseLock_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStreamBYOBReader*> reader(cx);
    reader = &args.thisv().toObject().as<ReadableStreamBYOBReader>();

    // Step 2: If this.[[ownerReadableStream]] is undefined, return.
    if (!ReaderHasStream(reader)) {
        args.rval().setUndefined();
        return true;
    }

    // Step 3: If this.[[readRequests]] is not empty, throw a TypeError exception.
    Value val = reader->getFixedSlot(ReaderSlot_Requests);
    if (!val.isUndefined()) {
        NativeObject* readRequests = &val.toObject().as<NativeObject>();
        uint32_t len = readRequests->getDenseInitializedLength();
        if (len != 0) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_READABLESTREAMREADER_NOT_EMPTY, "releaseLock");
            return false;
        }
    }

    // Step 4: Perform ! ReadableStreamReaderGenericRelease(this).
    return ReadableStreamReaderGenericRelease(cx, reader);
}

static bool
ReadableStreamBYOBReader_releaseLock(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamBYOBReader(this) is false,
    //         throw a TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamBYOBReader>,
                                ReadableStreamBYOBReader_releaseLock_impl>(cx, args);
}

static const JSPropertySpec ReadableStreamBYOBReader_properties[] = {
    JS_PSG("closed", ReadableStreamBYOBReader_closed, 0),
    JS_PS_END
};

static const JSFunctionSpec ReadableStreamBYOBReader_methods[] = {
    JS_FN("cancel",         ReadableStreamBYOBReader_cancel,        1, 0),
    JS_FN("read",           ReadableStreamBYOBReader_read,          1, 0),
    JS_FN("releaseLock",    ReadableStreamBYOBReader_releaseLock,   0, 0),
    JS_FS_END
};

CLASS_SPEC(ReadableStreamBYOBReader, 1, 3, 0, 0, JS_NULL_CLASS_OPS);

inline static MOZ_MUST_USE bool
ReadableStreamControllerCallPullIfNeeded(JSContext* cx, HandleNativeObject controller);

// Streams spec, 3.7.1. IsReadableStreamDefaultReader ( x )
// Implemented via intrinsic_isInstanceOfBuiltin<ReadableStreamDefaultReader>()

// Streams spec, 3.7.2. IsReadableStreamBYOBReader ( x )
// Implemented via intrinsic_isInstanceOfBuiltin<ReadableStreamBYOBReader>()

// Streams spec, 3.7.3. ReadableStreamReaderGenericCancel ( reader, reason )
static MOZ_MUST_USE JSObject*
ReadableStreamReaderGenericCancel(JSContext* cx, HandleNativeObject reader, HandleValue reason)
{
    // Step 1: Let stream be reader.[[ownerReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromReader(reader));

    // Step 2: Assert: stream is not undefined (implicit).

    // Step 3: Return ! ReadableStreamCancel(stream, reason).
    return &ReadableStreamCancel(cx, stream, reason)->as<PromiseObject>();
}

// Streams spec, 3.7.4. ReadableStreamReaderGenericInitialize ( reader, stream )
static MOZ_MUST_USE bool
ReadableStreamReaderGenericInitialize(JSContext* cx, HandleNativeObject reader,
                                      Handle<ReadableStream*> stream)
{
    // Step 1: Set reader.[[ownerReadableStream]] to stream.
    reader->setFixedSlot(ReaderSlot_Stream, ObjectValue(*stream));

    // Step 2: Set stream.[[reader]] to reader.
    stream->setFixedSlot(StreamSlot_Reader, ObjectValue(*reader));

    // Step 3: If stream.[[state]] is "readable",
    RootedObject promise(cx);
    if (stream->readable()) {
        // Step a: Set reader.[[closedPromise]] to a new promise.
        promise = PromiseObject::createSkippingExecutor(cx);
    } else if (stream->closed()) {
        // Step 4: Otherwise
        // Step a: If stream.[[state]] is "closed",
        // Step i: Set reader.[[closedPromise]] to a new promise resolved with
        //         undefined.
        promise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
    } else {
        // Step b: Otherwise,
        // Step i: Assert: stream.[[state]] is "errored".
        MOZ_ASSERT(stream->errored());

        // Step ii: Set reader.[[closedPromise]] to a new promise rejected with
        //          stream.[[storedError]].
        RootedValue storedError(cx, stream->getFixedSlot(StreamSlot_StoredError));
        promise = PromiseObject::unforgeableReject(cx, storedError);
    }

    if (!promise)
        return false;

    reader->setFixedSlot(ReaderSlot_ClosedPromise, ObjectValue(*promise));
    MarkPromiseAsHandled(&promise->as<PromiseObject>());
    return true;
}

// Streams spec, 3.7.5. ReadableStreamReaderGenericRelease ( reader )
static MOZ_MUST_USE bool
ReadableStreamReaderGenericRelease(JSContext* cx, HandleNativeObject reader)
{
    // Step 1: Assert: reader.[[ownerReadableStream]] is not undefined.
    Rooted<ReadableStream*> stream(cx, StreamFromReader(reader));

    // Step 2: Assert: reader.[[ownerReadableStream]].[[reader]] is reader.
    MOZ_ASSERT(&stream->getFixedSlot(StreamSlot_Reader).toObject() == reader);

    // Create an exception to reject promises with below. We don't have a
    // clean way to do this, unfortunately.
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_READABLESTREAMREADER_RELEASED);
    RootedValue exn(cx);
    // Not much we can do about uncatchable exceptions, just bail.
    if (!GetAndClearException(cx, &exn))
        return false;

    // Step 3: If reader.[[ownerReadableStream]].[[state]] is "readable", reject
    //         reader.[[closedPromise]] with a TypeError exception.
    if (stream->readable()) {
            Value val = reader->getFixedSlot(ReaderSlot_ClosedPromise);
            Rooted<PromiseObject*> closedPromise(cx, &val.toObject().as<PromiseObject>());
            if (!PromiseObject::reject(cx, closedPromise, exn))
                return false;
    } else {
        // Step 4: Otherwise, set reader.[[closedPromise]] to a new promise rejected
        //         with a TypeError exception.
        RootedObject closedPromise(cx, PromiseObject::unforgeableReject(cx, exn));
        if (!closedPromise)
            return false;
        reader->setFixedSlot(ReaderSlot_ClosedPromise, ObjectValue(*closedPromise));
        MarkPromiseAsHandled(&closedPromise->as<PromiseObject>());
    }

    // Step 5: Set reader.[[ownerReadableStream]].[[reader]] to undefined.
    stream->setFixedSlot(StreamSlot_Reader, UndefinedValue());

    // Step 6: Set reader.[[ownerReadableStream]] to undefined.
    reader->setFixedSlot(ReaderSlot_Stream, UndefinedValue());

    return true;
}

static MOZ_MUST_USE JSObject*
ReadableByteStreamControllerPullInto(JSContext* cx,
                                     Handle<ReadableByteStreamController*> controller,
                                     Handle<ArrayBufferViewObject*> view);

// Streams spec, 3.7.6. ReadableStreamBYOBReaderRead ( reader, view )
/* static */ MOZ_MUST_USE JSObject*
ReadableStreamBYOBReader::read(JSContext* cx, Handle<ReadableStreamBYOBReader*> reader,
                               Handle<ArrayBufferViewObject*> view)
{
    MOZ_ASSERT(reader->is<ReadableStreamBYOBReader>());

    // Step 1: Let stream be reader.[[ownerReadableStream]].
    // Step 2: Assert: stream is not undefined.
    Rooted<ReadableStream*> stream(cx, StreamFromReader(reader));

    // Step 3: Set stream.[[disturbed]] to true.
    SetStreamState(stream, StreamState(stream) | ReadableStream::Disturbed);

    // Step 4: If stream.[[state]] is "errored", return a promise rejected with
    //         stream.[[storedError]].
    if (stream->errored()) {
        RootedValue storedError(cx, stream->getFixedSlot(StreamSlot_StoredError));
        return PromiseObject::unforgeableReject(cx, storedError);
    }

    // Step 5: Return ! ReadableByteStreamControllerPullInto(stream.[[readableStreamController]], view).
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &ControllerFromStream(stream)->as<ReadableByteStreamController>();
    return ReadableByteStreamControllerPullInto(cx, controller, view);
}

static MOZ_MUST_USE JSObject*
ReadableStreamControllerPullSteps(JSContext* cx, HandleNativeObject controller);

// Streams spec, 3.7.7. ReadableStreamDefaultReaderRead ( reader )
MOZ_MUST_USE JSObject*
ReadableStreamDefaultReader::read(JSContext* cx, Handle<ReadableStreamDefaultReader*> reader)
{
    // Step 1: Let stream be reader.[[ownerReadableStream]].
    // Step 2: Assert: stream is not undefined.
    Rooted<ReadableStream*> stream(cx, StreamFromReader(reader));

    // Step 3: Set stream.[[disturbed]] to true.
    SetStreamState(stream, StreamState(stream) | ReadableStream::Disturbed);

    // Step 4: If stream.[[state]] is "closed", return a new promise resolved with
    //         ! CreateIterResultObject(undefined, true).
    if (stream->closed()) {
        RootedObject iterResult(cx, CreateIterResultObject(cx, UndefinedHandleValue, true));
        if (!iterResult)
            return nullptr;
        RootedValue iterResultVal(cx, ObjectValue(*iterResult));
        return PromiseObject::unforgeableResolve(cx, iterResultVal);
    }

    // Step 5: If stream.[[state]] is "errored", return a new promise rejected with
    //         stream.[[storedError]].
    if (stream->errored()) {
        RootedValue storedError(cx, stream->getFixedSlot(StreamSlot_StoredError));
        return PromiseObject::unforgeableReject(cx, storedError);
    }

    // Step 6: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // Step 7: Return ! stream.[[readableStreamController]].[[PullSteps]]().
    RootedNativeObject controller(cx, ControllerFromStream(stream));
    return ReadableStreamControllerPullSteps(cx, controller);
}

// Streams spec, 3.8.3, step 11.a.
// and
// Streams spec, 3.10.3, step 16.a.
static bool
ControllerStartHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedNativeObject controller(cx, TargetFromHandler<NativeObject>(args.callee()));

    // Step i: Set controller.[[started]] to true.
    AddControllerFlags(controller, ControllerFlag_Started);

    // Step ii: Assert: controller.[[pulling]] is false.
    // Step iii: Assert: controller.[[pullAgain]] is false.
    MOZ_ASSERT(!(ControllerFlags(controller) &
                 (ControllerFlag_Pulling | ControllerFlag_PullAgain)));

    // Step iv: Perform ! ReadableStreamDefaultControllerCallPullIfNeeded(controller).
    // or
    // Step iv: Perform ! ReadableByteStreamControllerCallPullIfNeeded((controller).
    if (!ReadableStreamControllerCallPullIfNeeded(cx, controller))
        return false;
    args.rval().setUndefined();
    return true;
}

static MOZ_MUST_USE bool
ReadableStreamDefaultControllerErrorIfNeeded(JSContext* cx,
                                             Handle<ReadableStreamDefaultController*> controller,
                                             HandleValue e);

static MOZ_MUST_USE bool
ReadableStreamControllerError(JSContext* cx, HandleNativeObject controller, HandleValue e);

// Streams spec, 3.8.3, step 11.b.
// and
// Streams spec, 3.10.3, step 16.b.
static bool
ControllerStartFailedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedNativeObject controllerObj(cx, TargetFromHandler<NativeObject>(args.callee()));

    // 3.8.3, Step 11.b.i:
    // Perform ! ReadableStreamDefaultControllerErrorIfNeeded(controller, r).
    if (controllerObj->is<ReadableStreamDefaultController>()) {
        Rooted<ReadableStreamDefaultController*> controller(cx);
        controller = &controllerObj->as<ReadableStreamDefaultController>();
        return ReadableStreamDefaultControllerErrorIfNeeded(cx, controller, args.get(0));
    }

    // 3.10.3, Step 16.b.i: If stream.[[state]] is "readable", perform
    //                      ! ReadableByteStreamControllerError(controller, r).
    if (StreamFromController(controllerObj)->readable())
        return ReadableStreamControllerError(cx, controllerObj, args.get(0));

    args.rval().setUndefined();
    return true;
}

static MOZ_MUST_USE bool
ValidateAndNormalizeHighWaterMark(JSContext* cx,
                                  HandleValue highWaterMarkVal,
                                  double* highWaterMark);

static MOZ_MUST_USE bool
ValidateAndNormalizeQueuingStrategy(JSContext* cx,
                                    HandleValue size,
                                    HandleValue highWaterMarkVal,
                                    double* highWaterMark);

// Streams spec, 3.8.3 new ReadableStreamDefaultController ( stream, underlyingSource,
//                                                           size, highWaterMark )
// Steps 3 - 11.
static MOZ_MUST_USE ReadableStreamDefaultController*
CreateReadableStreamDefaultController(JSContext* cx, Handle<ReadableStream*> stream,
                                      HandleValue underlyingSource, HandleValue size,
                                      HandleValue highWaterMarkVal)
{
    Rooted<ReadableStreamDefaultController*> controller(cx);
    controller = NewBuiltinClassInstance<ReadableStreamDefaultController>(cx);
    if (!controller)
        return nullptr;

    // Step 3: Set this.[[controlledReadableStream]] to stream.
    controller->setFixedSlot(ControllerSlot_Stream, ObjectValue(*stream));

    // Step 4: Set this.[[underlyingSource]] to underlyingSource.
    controller->setFixedSlot(ControllerSlot_UnderlyingSource, underlyingSource);

    // Step 5: Perform ! ResetQueue(this).
    if (!ResetQueue(cx, controller))
        return nullptr;

    // Step 6: Set this.[[started]], this.[[closeRequested]], this.[[pullAgain]],
    //         and this.[[pulling]] to false.
    controller->setFixedSlot(ControllerSlot_Flags, Int32Value(0));

    // Step 7: Let normalizedStrategy be
    //         ? ValidateAndNormalizeQueuingStrategy(size, highWaterMark).
    double highWaterMark;
    if (!ValidateAndNormalizeQueuingStrategy(cx, size, highWaterMarkVal, &highWaterMark))
        return nullptr;

    // Step 8: Set this.[[strategySize]] to normalizedStrategy.[[size]] and
    //         this.[[strategyHWM]] to normalizedStrategy.[[highWaterMark]].
    controller->setFixedSlot(DefaultControllerSlot_StrategySize, size);
    controller->setFixedSlot(ControllerSlot_StrategyHWM, NumberValue(highWaterMark));

    // Step 9: Let controller be this (implicit).

    // Step 10: Let startResult be
    //          ? InvokeOrNoop(underlyingSource, "start", « this »).
    RootedValue startResult(cx);
    RootedValue controllerVal(cx, ObjectValue(*controller));
    if (!InvokeOrNoop(cx, underlyingSource, cx->names().start, controllerVal, &startResult))
        return nullptr;

    // Step 11: Let startPromise be a promise resolved with startResult:
    RootedObject startPromise(cx, PromiseObject::unforgeableResolve(cx, startResult));
    if (!startPromise)
        return nullptr;

    RootedObject onStartFulfilled(cx, NewHandler(cx, ControllerStartHandler, controller));
    if (!onStartFulfilled)
        return nullptr;

    RootedObject onStartRejected(cx, NewHandler(cx, ControllerStartFailedHandler, controller));
    if (!onStartRejected)
        return nullptr;

    if (!JS::AddPromiseReactions(cx, startPromise, onStartFulfilled, onStartRejected))
        return nullptr;

    return controller;
}

bool
ReadableStreamDefaultController::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_CONSTRUCTOR,
                              "ReadableStreamDefaultController");
    return false;
}

static MOZ_MUST_USE double
ReadableStreamControllerGetDesiredSizeUnchecked(NativeObject* controller);

// Streams spec, 3.8.4.1. get desiredSize
// and
// Streams spec, 3.10.4.2. get desiredSize
static MOZ_MUST_USE bool
ReadableStreamController_desiredSize_impl(JSContext* cx, const CallArgs& args)
{
    RootedNativeObject controller(cx);
    controller = &args.thisv().toObject().as<NativeObject>();

    // Streams spec, 3.9.8. steps 1-4.
    // 3.9.8. Step 1: Let stream be controller.[[controlledReadableStream]].
    ReadableStream* stream = StreamFromController(controller);

    // 3.9.8. Step 2: Let state be stream.[[state]].
    // 3.9.8. Step 3: If state is "errored", return null.
    if (stream->errored()) {
        args.rval().setNull();
        return true;
    }

    // 3.9.8. Step 4: If state is "closed", return 0.
    if (stream->closed()) {
        args.rval().setInt32(0);
        return true;
    }

    // Step 2: Return ! ReadableStreamDefaultControllerGetDesiredSize(this).
    args.rval().setNumber(ReadableStreamControllerGetDesiredSizeUnchecked(controller));
    return true;
}

static bool
ReadableStreamDefaultController_desiredSize(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamDefaultController(this) is false, throw a
    //         TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamDefaultController>,
                                ReadableStreamController_desiredSize_impl>(cx, args);
}

static MOZ_MUST_USE bool
ReadableStreamDefaultControllerClose(JSContext* cx,
                                     Handle<ReadableStreamDefaultController*> controller);

// Unified implementation of steps 2-3 of 3.8.4.2 and 3.10.4.3.
static MOZ_MUST_USE bool
VerifyControllerStateForClosing(JSContext* cx, HandleNativeObject controller)
{
    // Step 2: If this.[[closeRequested]] is true, throw a TypeError exception.
    if (ControllerFlags(controller) & ControllerFlag_CloseRequested) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_CLOSED, "close");
        return false;
    }

    // Step 3: If this.[[controlledReadableStream]].[[state]] is not "readable",
    //         throw a TypeError exception.
    ReadableStream* stream = StreamFromController(controller);
    if (!stream->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE, "close");
        return false;
    }

    return true;
}

MOZ_MUST_USE static bool
ReadableStreamDefaultControllerCanCloseOrEnqueue(HandleNativeObject controller)
{
    return !(ControllerFlags(controller) & ControllerFlag_CloseRequested) &&
           StreamFromController(controller)->readable();
}

// Streams spec, 3.8.4.2 close()
static MOZ_MUST_USE bool
ReadableStreamDefaultController_close_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<ReadableStreamDefaultController>();

    // Steps 2-3.
    if (!VerifyControllerStateForClosing(cx, controller))
        return false;

    // Step 4: Perform ! ReadableStreamDefaultControllerClose(this).
    if (!ReadableStreamDefaultControllerClose(cx, controller))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
ReadableStreamDefaultController_close(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamDefaultController(this) is false, throw a
    //         TypeError exception.

    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamDefaultController>,
                                ReadableStreamDefaultController_close_impl>(cx, args);
}

static MOZ_MUST_USE bool
ReadableStreamDefaultControllerEnqueue(JSContext* cx,
                                       Handle<ReadableStreamDefaultController*> controller,
                                       HandleValue chunk);

// Streams spec, 3.8.4.3. enqueue ( chunk )
static MOZ_MUST_USE bool
ReadableStreamDefaultController_enqueue_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<ReadableStreamDefaultController>();

    // Step 2: If this.[[closeRequested]] is true, throw a TypeError exception.
    if (ControllerFlags(controller) & ControllerFlag_CloseRequested) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_CLOSED, "close");
        return false;
    }

    // Step 3: If this.[[controlledReadableStream]].[[state]] is not "readable",
    //         throw a TypeError exception.
    ReadableStream* stream = StreamFromController(controller);
    if (!stream->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE, "close");
        return false;
    }

    // Step 4: Return ! ReadableStreamDefaultControllerEnqueue(this, chunk).
    if (!ReadableStreamDefaultControllerEnqueue(cx, controller, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
ReadableStreamDefaultController_enqueue(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamDefaultController(this) is false, throw a
    //         TypeError exception.

    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamDefaultController>,
                                ReadableStreamDefaultController_enqueue_impl>(cx, args);
}

// Streams spec, 3.8.4.4. error ( e )
static MOZ_MUST_USE bool
ReadableStreamDefaultController_error_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<ReadableStreamDefaultController>();

    // Step 2: Let stream be this.[[controlledReadableStream]].
    // Step 3: If stream.[[state]] is not "readable", throw a TypeError exception.
    if (!StreamFromController(controller)->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE, "error");
        return false;
    }

    // Step 4: Perform ! ReadableStreamDefaultControllerError(this, e).
    if (!ReadableStreamControllerError(cx, controller, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
ReadableStreamDefaultController_error(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamDefaultController(this) is false, throw a
    //         TypeError exception.

    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamDefaultController>,
                                ReadableStreamDefaultController_error_impl>(cx, args);
}

static const JSPropertySpec ReadableStreamDefaultController_properties[] = {
    JS_PSG("desiredSize", ReadableStreamDefaultController_desiredSize, 0),
    JS_PS_END
};

static const JSFunctionSpec ReadableStreamDefaultController_methods[] = {
    JS_FN("close",      ReadableStreamDefaultController_close,      0, 0),
    JS_FN("enqueue",    ReadableStreamDefaultController_enqueue,    1, 0),
    JS_FN("error",      ReadableStreamDefaultController_error,      1, 0),
    JS_FS_END
};

CLASS_SPEC(ReadableStreamDefaultController, 0, 7, 0, 0, JS_NULL_CLASS_OPS);

/**
 * Unified implementation of ReadableStream controllers' [[CancelSteps]] internal
 * methods.
 * Streams spec, 3.8.5.1. [[CancelSteps]] ( reason )
 * and
 * Streams spec, 3.10.5.1. [[CancelSteps]] ( reason )
 */
static MOZ_MUST_USE JSObject*
ReadableStreamControllerCancelSteps(JSContext* cx, HandleNativeObject controller,
                                    HandleValue reason)
{
    MOZ_ASSERT(IsReadableStreamController(controller));

    // Step 1 of 3.10.5.1: If this.[[pendingPullIntos]] is not empty,
    if (!controller->is<ReadableStreamDefaultController>()) {
        Value val = controller->getFixedSlot(ByteControllerSlot_PendingPullIntos);
        RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());

        if (pendingPullIntos->getDenseInitializedLength() != 0) {
            // Step a: Let firstDescriptor be the first element of
            //         this.[[pendingPullIntos]].
            // Step b: Set firstDescriptor.[[bytesFilled]] to 0.
            Rooted<PullIntoDescriptor*> firstDescriptor(cx);
            firstDescriptor = PeekList<PullIntoDescriptor>(pendingPullIntos);
            firstDescriptor->setBytesFilled(0);
        }
    }

    // Step 1 of 3.8.5.1, step 2 of 3.10.5.1: Perform ! ResetQueue(this).
    if (!ResetQueue(cx, controller))
        return nullptr;

    // Step 2 of 3.8.5.1, step 3 of 3.10.5.1:
    // Return ! PromiseInvokeOrNoop(this.[[underlying(Byte)Source]],
    //                              "cancel", « reason »)
    RootedValue underlyingSource(cx);
    underlyingSource = controller->getFixedSlot(ControllerSlot_UnderlyingSource);

    if (Is<TeeState>(underlyingSource)) {
        Rooted<TeeState*> teeState(cx, &underlyingSource.toObject().as<TeeState>());
        Rooted<ReadableStreamDefaultController*> defaultController(cx);
        defaultController = &controller->as<ReadableStreamDefaultController>();
        return ReadableStreamTee_Cancel(cx, teeState, defaultController, reason);
    }

    if (ControllerFlags(controller) & ControllerFlag_ExternalSource) {
        void* source = underlyingSource.toPrivate();
        Rooted<ReadableStream*> stream(cx, StreamFromController(controller));
        RootedValue rval(cx);
        rval = cx->runtime()->readableStreamCancelCallback(cx, stream, source,
                                                           stream->embeddingFlags(), reason);
        return PromiseObject::unforgeableResolve(cx, rval);
    }

    return PromiseInvokeOrNoop(cx, underlyingSource, cx->names().cancel, reason);
}

inline static MOZ_MUST_USE bool
DequeueValue(JSContext* cx, HandleNativeObject container, MutableHandleValue chunk);

// Streams spec, 3.8.5.2. ReadableStreamDefaultController [[PullSteps]]()
static JSObject*
ReadableStreamDefaultControllerPullSteps(JSContext* cx, HandleNativeObject controller)
{
    MOZ_ASSERT(controller->is<ReadableStreamDefaultController>());

    // Step 1: Let stream be this.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: If this.[[queue]] is not empty,
    RootedNativeObject queue(cx);
    RootedValue val(cx, controller->getFixedSlot(QueueContainerSlot_Queue));
    if (val.isObject())
        queue = &val.toObject().as<NativeObject>();

    if (queue && queue->getDenseInitializedLength() != 0) {
        // Step a: Let chunk be ! DequeueValue(this.[[queue]]).
        RootedValue chunk(cx);
        if (!DequeueValue(cx, controller, &chunk))
            return nullptr;

        // Step b: If this.[[closeRequested]] is true and this.[[queue]] is empty,
        //         perform ! ReadableStreamClose(stream).
        bool closeRequested = ControllerFlags(controller) & ControllerFlag_CloseRequested;
        if (closeRequested && queue->getDenseInitializedLength() == 0) {
            if (!ReadableStreamCloseInternal(cx, stream))
                return nullptr;
        }

        // Step c: Otherwise, perform ! ReadableStreamDefaultControllerCallPullIfNeeded(this).
        else {
        if (!ReadableStreamControllerCallPullIfNeeded(cx, controller))
            return nullptr;
        }

        // Step d: Return a promise resolved with ! CreateIterResultObject(chunk, false).
        RootedObject iterResultObj(cx, CreateIterResultObject(cx, chunk, false));
        if (!iterResultObj)
          return nullptr;
        RootedValue iterResult(cx, ObjectValue(*iterResultObj));
        return PromiseObject::unforgeableResolve(cx, iterResult);
    }

    // Step 3: Let pendingPromise be ! ReadableStreamAddReadRequest(stream).
    Rooted<PromiseObject*> pendingPromise(cx, ReadableStreamAddReadRequest(cx, stream));
    if (!pendingPromise)
        return nullptr;

    // Step 4: Perform ! ReadableStreamDefaultControllerCallPullIfNeeded(this).
    if (!ReadableStreamControllerCallPullIfNeeded(cx, controller))
        return nullptr;

    // Step 5: Return pendingPromise.
    return pendingPromise;
}

// Streams spec, 3.9.2 and 3.12.3. step 7:
// Upon fulfillment of pullPromise,
static bool
ControllerPullHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedNativeObject controller(cx, TargetFromHandler<NativeObject>(args.callee()));
    uint32_t flags = ControllerFlags(controller);

    // Step a: Set controller.[[pulling]] to false.
    // Step b.i: Set controller.[[pullAgain]] to false.
    RemoveControllerFlags(controller, ControllerFlag_Pulling | ControllerFlag_PullAgain);

    // Step b: If controller.[[pullAgain]] is true,
    if (flags & ControllerFlag_PullAgain) {
        // Step ii: Perform ! ReadableByteStreamControllerCallPullIfNeeded(controller).
        if (!ReadableStreamControllerCallPullIfNeeded(cx, controller))
            return false;
    }

    args.rval().setUndefined();
    return true;
}

// Streams spec, 3.9.2 and 3.12.3. step 8:
// Upon rejection of pullPromise with reason e,
static bool
ControllerPullFailedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedNativeObject controller(cx, TargetFromHandler<NativeObject>(args.callee()));
    HandleValue e = args.get(0);

    // Step a: If controller.[[controlledReadableStream]].[[state]] is "readable",
    //         perform ! ReadableByteStreamControllerError(controller, e).
    if (StreamFromController(controller)->readable()) {
        if (!ReadableStreamControllerError(cx, controller, e))
            return false;
    }

    args.rval().setUndefined();
    return true;
}

static bool
ReadableStreamControllerShouldCallPull(NativeObject* controller);

static MOZ_MUST_USE double
ReadableStreamControllerGetDesiredSizeUnchecked(NativeObject* controller);

// Streams spec, 3.9.2 ReadableStreamDefaultControllerCallPullIfNeeded ( controller )
// and
// Streams spec, 3.12.3. ReadableByteStreamControllerCallPullIfNeeded ( controller )
inline static MOZ_MUST_USE bool
ReadableStreamControllerCallPullIfNeeded(JSContext* cx, HandleNativeObject controller)
{
    // Step 1: Let shouldPull be
    //         ! ReadableByteStreamControllerShouldCallPull(controller).
    bool shouldPull = ReadableStreamControllerShouldCallPull(controller);

    // Step 2: If shouldPull is false, return.
    if (!shouldPull)
        return true;

    // Step 3: If controller.[[pulling]] is true,
    if (ControllerFlags(controller) & ControllerFlag_Pulling) {
        // Step a: Set controller.[[pullAgain]] to true.
        AddControllerFlags(controller, ControllerFlag_PullAgain);

        // Step b: Return.
        return true;
    }

    // Step 4: Assert: controller.[[pullAgain]] is false.
    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_PullAgain));

    // Step 5: Set controller.[[pulling]] to true.
    AddControllerFlags(controller, ControllerFlag_Pulling);

    // Step 6: Let pullPromise be
    //         ! PromiseInvokeOrNoop(controller.[[underlyingByteSource]], "pull", controller).
    RootedObject pullPromise(cx);
    RootedValue underlyingSource(cx);
    underlyingSource = controller->getFixedSlot(ControllerSlot_UnderlyingSource);
    RootedValue controllerVal(cx, ObjectValue(*controller));

    if (Is<TeeState>(underlyingSource)) {
        Rooted<TeeState*> teeState(cx, &underlyingSource.toObject().as<TeeState>());
        Rooted<ReadableStream*> stream(cx, StreamFromController(controller));
        pullPromise = ReadableStreamTee_Pull(cx, teeState, stream);
    } else if (ControllerFlags(controller) & ControllerFlag_ExternalSource) {
        void* source = underlyingSource.toPrivate();
        Rooted<ReadableStream*> stream(cx, StreamFromController(controller));
        double desiredSize = ReadableStreamControllerGetDesiredSizeUnchecked(controller);
        cx->runtime()->readableStreamDataRequestCallback(cx, stream, source,
                                                         stream->embeddingFlags(), desiredSize);
        pullPromise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
    } else {
        pullPromise = PromiseInvokeOrNoop(cx, underlyingSource, cx->names().pull, controllerVal);
    }
    if (!pullPromise || !pullPromise->is<PromiseObject>())
        return false;

    RootedObject onPullFulfilled(cx, NewHandler(cx, ControllerPullHandler, controller));
    if (!onPullFulfilled)
        return false;

    RootedObject onPullRejected(cx, NewHandler(cx, ControllerPullFailedHandler, controller));
    if (!onPullRejected)
        return false;

    return JS::AddPromiseReactions(cx, pullPromise, onPullFulfilled, onPullRejected);

    // Steps 7-8 implemented in functions above.
}

// Streams spec, 3.9.3. ReadableStreamDefaultControllerShouldCallPull ( controller )
// and
// Streams spec, 3.12.24. ReadableByteStreamControllerShouldCallPull ( controller )
static bool
ReadableStreamControllerShouldCallPull(NativeObject* controller)
{
    // Step 1: Let stream be controller.[[controlledReadableStream]].
    ReadableStream* stream = StreamFromController(controller);

    // Step 2: If stream.[[state]] is "closed" or stream.[[state]] is "errored",
    //         return false.
    // or, equivalently
    // Step 2: If stream.[[state]] is not "readable", return false.
    if (!stream->readable())
        return false;

    // Step 3: If controller.[[closeRequested]] is true, return false.
    uint32_t flags = ControllerFlags(controller);
    if (flags & ControllerFlag_CloseRequested)
        return false;

    // Step 4: If controller.[[started]] is false, return false.
    if (!(flags & ControllerFlag_Started))
        return false;

    // Step 5: If ! IsReadableStreamLocked(stream) is true and
    //         ! ReadableStreamGetNumReadRequests(stream) > 0, return true.
    // Steps 5-6 of 3.12.24 are equivalent in our implementation.
    if (stream->locked() && ReadableStreamGetNumReadRequests(stream) > 0)
        return true;

    // Step 6: Let desiredSize be ReadableStreamDefaultControllerGetDesiredSize(controller).
    double desiredSize = ReadableStreamControllerGetDesiredSizeUnchecked(controller);

    // Step 7: If desiredSize > 0, return true.
    // Step 8: Return false.
    // Steps 7-8 of 3.12.24 are equivalent in our implementation.
    return desiredSize > 0;
}

// Streams spec, 3.9.4. ReadableStreamDefaultControllerClose ( controller )
static MOZ_MUST_USE bool
ReadableStreamDefaultControllerClose(JSContext* cx,
                                     Handle<ReadableStreamDefaultController*> controller)
{
    // Step 1: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: Assert: controller.[[closeRequested]] is false.
    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_CloseRequested));

    // Step 3: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // Step 4: Set controller.[[closeRequested]] to true.
    AddControllerFlags(controller, ControllerFlag_CloseRequested);

    // Step 5: If controller.[[queue]] is empty, perform ! ReadableStreamClose(stream).
    RootedNativeObject queue(cx);
    queue = &controller->getFixedSlot(QueueContainerSlot_Queue).toObject().as<NativeObject>();
    if (queue->getDenseInitializedLength() == 0)
        return ReadableStreamCloseInternal(cx, stream);

    return true;
}

static MOZ_MUST_USE bool
EnqueueValueWithSize(JSContext* cx, HandleNativeObject container, HandleValue value,
                     HandleValue sizeVal);

// Streams spec, 3.9.5. ReadableStreamDefaultControllerEnqueue ( controller, chunk )
static MOZ_MUST_USE bool
ReadableStreamDefaultControllerEnqueue(JSContext* cx,
                                       Handle<ReadableStreamDefaultController*> controller,
                                       HandleValue chunk)
{
    // Step 1: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: Assert: controller.[[closeRequested]] is false.
    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_CloseRequested));

    // Step 3: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // Step 4: If ! IsReadableStreamLocked(stream) is true and
    //         ! ReadableStreamGetNumReadRequests(stream) > 0, perform
    //         ! ReadableStreamFulfillReadRequest(stream, chunk, false).
    if (stream->locked() && ReadableStreamGetNumReadRequests(stream) > 0) {
        if (!ReadableStreamFulfillReadOrReadIntoRequest(cx, stream, chunk, false))
            return false;
    } else {
        // Step 5: Otherwise,
        // Step a: Let chunkSize be 1.
        RootedValue chunkSize(cx, NumberValue(1));
        bool success = true;

        // Step b: If controller.[[strategySize]] is not undefined,
        RootedValue strategySize(cx);
        strategySize = controller->getFixedSlot(DefaultControllerSlot_StrategySize);
        if (!strategySize.isUndefined()) {
            // Step i: Set chunkSize to Call(stream.[[strategySize]], undefined, chunk).
            success = Call(cx, strategySize, UndefinedHandleValue, chunk, &chunkSize);
        }

        // Step c: Let enqueueResult be
        //         EnqueueValueWithSize(controller, chunk, chunkSize).
        if (success)
            success = EnqueueValueWithSize(cx, controller, chunk, chunkSize);

        if (!success) {
            // Step b.ii: If chunkSize is an abrupt completion,
            // and
            // Step d: If enqueueResult is an abrupt completion,
            RootedValue exn(cx);
            if (!cx->getPendingException(&exn))
                return false;

            // Step b.ii.1: Perform
            //         ! ReadableStreamDefaultControllerErrorIfNeeded(controller,
            //                                                        chunkSize.[[Value]]).
            if (!ReadableStreamDefaultControllerErrorIfNeeded(cx, controller, exn))
                return false;

            // Step b.ii.2: Return chunkSize.
            return false;
        }
    }

    // Step 6: Perform ! ReadableStreamDefaultControllerCallPullIfNeeded(controller).
    if (!ReadableStreamControllerCallPullIfNeeded(cx, controller))
        return false;

    // Step 7: Return.
    return true;
}

static MOZ_MUST_USE bool
ReadableByteStreamControllerClearPendingPullIntos(JSContext* cx, HandleNativeObject controller);

// Streams spec, 3.9.6. ReadableStreamDefaultControllerError ( controller, e )
// and
// Streams spec, 3.12.10. ReadableByteStreamControllerError ( controller, e )
static MOZ_MUST_USE bool
ReadableStreamControllerError(JSContext* cx, HandleNativeObject controller, HandleValue e)
{
    MOZ_ASSERT(IsReadableStreamController(controller));

    // Step 1: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // Step 3 of 3.12.10:
    // Perform ! ReadableByteStreamControllerClearPendingPullIntos(controller).
    if (controller->is<ReadableByteStreamController>()) {
        Rooted<ReadableByteStreamController*> byteStreamController(cx);
        byteStreamController = &controller->as<ReadableByteStreamController>();
        if (!ReadableByteStreamControllerClearPendingPullIntos(cx, byteStreamController))
            return false;
    }

    // Step 3 (or 4): Perform ! ResetQueue(controller).
    if (!ResetQueue(cx, controller))
        return false;

    // Step 4 (or 5): Perform ! ReadableStreamError(stream, e).
    return ReadableStreamErrorInternal(cx, stream, e);
}

// Streams spec, 3.9.7. ReadableStreamDefaultControllerErrorIfNeeded ( controller, e ) nothrow
static MOZ_MUST_USE bool
ReadableStreamDefaultControllerErrorIfNeeded(JSContext* cx,
                                             Handle<ReadableStreamDefaultController*> controller,
                                             HandleValue e)
{
    // Step 1: If controller.[[controlledReadableStream]].[[state]] is "readable",
    //         perform ! ReadableStreamDefaultControllerError(controller, e).
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));
    if (stream->readable())
        return ReadableStreamControllerError(cx, controller, e);
    return true;
}

// Streams spec, 3.9.8. ReadableStreamDefaultControllerGetDesiredSize ( controller )
// and
// Streams spec 3.12.13. ReadableByteStreamControllerGetDesiredSize ( controller )
static MOZ_MUST_USE double
ReadableStreamControllerGetDesiredSizeUnchecked(NativeObject* controller)
{
    // Steps 1-4 done at callsites, so only assert that they have been done.
#if DEBUG
    ReadableStream* stream = StreamFromController(controller);
    MOZ_ASSERT(!(stream->errored() || stream->closed()));
#endif // DEBUG

    // Step 5: Return controller.[[strategyHWM]] − controller.[[queueTotalSize]].
    double strategyHWM = controller->getFixedSlot(ControllerSlot_StrategyHWM).toNumber();
    double queueSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    return strategyHWM - queueSize;
}

// Streams spec, 3.10.3 new ReadableByteStreamController ( stream, underlyingSource,
//                                                         highWaterMark )
// Steps 3 - 16.
static MOZ_MUST_USE ReadableByteStreamController*
CreateReadableByteStreamController(JSContext* cx, Handle<ReadableStream*> stream,
                                   HandleValue underlyingByteSource,
                                   HandleValue highWaterMarkVal)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = NewBuiltinClassInstance<ReadableByteStreamController>(cx);
    if (!controller)
        return nullptr;

    // Step 3: Set this.[[controlledReadableStream]] to stream.
    controller->setFixedSlot(ControllerSlot_Stream, ObjectValue(*stream));

    // Step 4: Set this.[[underlyingByteSource]] to underlyingByteSource.
    controller->setFixedSlot(ControllerSlot_UnderlyingSource, underlyingByteSource);

    // Step 5: Set this.[[pullAgain]], and this.[[pulling]] to false.
    controller->setFixedSlot(ControllerSlot_Flags, Int32Value(0));

    // Step 6: Perform ! ReadableByteStreamControllerClearPendingPullIntos(this).
    if (!ReadableByteStreamControllerClearPendingPullIntos(cx, controller))
        return nullptr;

    // Step 7: Perform ! ResetQueue(this).
    if (!ResetQueue(cx, controller))
        return nullptr;

    // Step 8: Set this.[[started]] and this.[[closeRequested]] to false.
    // These should be false by default, unchanged since step 5.
    MOZ_ASSERT(ControllerFlags(controller) == 0);

    // Step 9: Set this.[[strategyHWM]] to
    //         ? ValidateAndNormalizeHighWaterMark(highWaterMark).
    double highWaterMark;
    if (!ValidateAndNormalizeHighWaterMark(cx, highWaterMarkVal, &highWaterMark))
        return nullptr;
    controller->setFixedSlot(ControllerSlot_StrategyHWM, NumberValue(highWaterMark));

    // Step 10: Let autoAllocateChunkSize be
    //          ? GetV(underlyingByteSource, "autoAllocateChunkSize").
    RootedValue autoAllocateChunkSize(cx);
    if (!GetProperty(cx, underlyingByteSource, cx->names().autoAllocateChunkSize,
                     &autoAllocateChunkSize))
    {
        return nullptr;
    }

    // Step 11: If autoAllocateChunkSize is not undefined,
    if (!autoAllocateChunkSize.isUndefined()) {
        // Step a: If ! IsInteger(autoAllocateChunkSize) is false, or if
        //         autoAllocateChunkSize ≤ 0, throw a RangeError exception.
        if (!IsInteger(autoAllocateChunkSize) || autoAllocateChunkSize.toNumber() <= 0) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_READABLEBYTESTREAMCONTROLLER_BAD_CHUNKSIZE);
            return nullptr;
    }
    }

    // Step 12: Set this.[[autoAllocateChunkSize]] to autoAllocateChunkSize.
    controller->setFixedSlot(ByteControllerSlot_AutoAllocateSize, autoAllocateChunkSize);

    // Step 13: Set this.[[pendingPullIntos]] to a new empty List.
    if (!SetNewList(cx, controller, ByteControllerSlot_PendingPullIntos))
        return nullptr;

    // Step 14: Let controller be this (implicit).

    // Step 15: Let startResult be
    //          ? InvokeOrNoop(underlyingSource, "start", « this »).
    RootedValue startResult(cx);
    RootedValue controllerVal(cx, ObjectValue(*controller));
    if (!InvokeOrNoop(cx, underlyingByteSource, cx->names().start, controllerVal, &startResult))
        return nullptr;

    // Step 16: Let startPromise be a promise resolved with startResult:
    RootedObject startPromise(cx, PromiseObject::unforgeableResolve(cx, startResult));
    if (!startPromise)
        return nullptr;

    RootedObject onStartFulfilled(cx, NewHandler(cx, ControllerStartHandler, controller));
    if (!onStartFulfilled)
        return nullptr;

    RootedObject onStartRejected(cx, NewHandler(cx, ControllerStartFailedHandler, controller));
    if (!onStartRejected)
        return nullptr;

    if (!JS::AddPromiseReactions(cx, startPromise, onStartFulfilled, onStartRejected))
        return nullptr;

    return controller;
}

bool
ReadableByteStreamController::hasExternalSource() {
    return ControllerFlags(this) & ControllerFlag_ExternalSource;
}

bool
ReadableByteStreamController::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_CONSTRUCTOR,
                              "ReadableByteStreamController");
    return false;
}

// Version of the ReadableByteStreamConstructor that's specialized for
// handling external, embedding-provided, underlying sources.
static MOZ_MUST_USE ReadableByteStreamController*
CreateReadableByteStreamController(JSContext* cx, Handle<ReadableStream*> stream,
                                   void* underlyingSource)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = NewBuiltinClassInstance<ReadableByteStreamController>(cx);
    if (!controller)
        return nullptr;

    // Step 3: Set this.[[controlledReadableStream]] to stream.
    controller->setFixedSlot(ControllerSlot_Stream, ObjectValue(*stream));

    // Step 4: Set this.[[underlyingByteSource]] to underlyingByteSource.
    controller->setFixedSlot(ControllerSlot_UnderlyingSource, PrivateValue(underlyingSource));

    // Step 5: Set this.[[pullAgain]], and this.[[pulling]] to false.
    controller->setFixedSlot(ControllerSlot_Flags, Int32Value(ControllerFlag_ExternalSource));

    // Step 6: Perform ! ReadableByteStreamControllerClearPendingPullIntos(this).
    // Omitted.

    // Step 7: Perform ! ResetQueue(this).
    controller->setFixedSlot(QueueContainerSlot_TotalSize, Int32Value(0));

    // Step 8: Set this.[[started]] and this.[[closeRequested]] to false.
    // Step 9: Set this.[[strategyHWM]] to
    //         ? ValidateAndNormalizeHighWaterMark(highWaterMark).
    controller->setFixedSlot(ControllerSlot_StrategyHWM, Int32Value(0));

    // Step 10: Let autoAllocateChunkSize be
    //          ? GetV(underlyingByteSource, "autoAllocateChunkSize").
    // Step 11: If autoAllocateChunkSize is not undefined,
    // Step 12: Set this.[[autoAllocateChunkSize]] to autoAllocateChunkSize.
    // Omitted.

    // Step 13: Set this.[[pendingPullIntos]] to a new empty List.
    if (!SetNewList(cx, controller, ByteControllerSlot_PendingPullIntos))
        return nullptr;

    // Step 14: Let controller be this (implicit).
    // Step 15: Let startResult be
    //          ? InvokeOrNoop(underlyingSource, "start", « this »).
    // Omitted.

    // Step 16: Let startPromise be a promise resolved with startResult:
    RootedObject startPromise(cx, PromiseObject::unforgeableResolve(cx, UndefinedHandleValue));
    if (!startPromise)
        return nullptr;

    RootedObject onStartFulfilled(cx, NewHandler(cx, ControllerStartHandler, controller));
    if (!onStartFulfilled)
        return nullptr;

    RootedObject onStartRejected(cx, NewHandler(cx, ControllerStartFailedHandler, controller));
    if (!onStartRejected)
        return nullptr;

    if (!JS::AddPromiseReactions(cx, startPromise, onStartFulfilled, onStartRejected))
        return nullptr;

    return controller;
}

static MOZ_MUST_USE ReadableStreamBYOBRequest*
CreateReadableStreamBYOBRequest(JSContext* cx, Handle<ReadableByteStreamController*> controller,
                                HandleObject view);

// Streams spec, 3.10.4.1. get byobRequest
static MOZ_MUST_USE bool
ReadableByteStreamController_byobRequest_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &args.thisv().toObject().as<ReadableByteStreamController>();

    // Step 2: If this.[[byobRequest]] is undefined and this.[[pendingPullIntos]]
    //         is not empty,
    Value val = controller->getFixedSlot(ByteControllerSlot_BYOBRequest);
    RootedValue byobRequest(cx, val);
    val = controller->getFixedSlot(ByteControllerSlot_PendingPullIntos);
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());

    if (byobRequest.isUndefined() && pendingPullIntos->getDenseInitializedLength() != 0) {
        // Step a: Let firstDescriptor be the first element of this.[[pendingPullIntos]].
        Rooted<PullIntoDescriptor*> firstDescriptor(cx);
        firstDescriptor = PeekList<PullIntoDescriptor>(pendingPullIntos);

        // Step b: Let view be ! Construct(%Uint8Array%,
        //  « firstDescriptor.[[buffer]],
        //  firstDescriptor.[[byteOffset]] + firstDescriptor.[[bytesFilled]],
        //  firstDescriptor.[[byteLength]] − firstDescriptor.[[bytesFilled]] »).
        RootedArrayBufferObject buffer(cx, firstDescriptor->buffer());
        uint32_t bytesFilled = firstDescriptor->bytesFilled();
        RootedObject view(cx, JS_NewUint8ArrayWithBuffer(cx, buffer,
                                                         firstDescriptor->byteOffset() + bytesFilled,
                                                         firstDescriptor->byteLength() - bytesFilled));
        if (!view)
            return false;

        // Step c: Set this.[[byobRequest]] to
        //         ! Construct(ReadableStreamBYOBRequest, « this, view »).
        RootedObject request(cx, CreateReadableStreamBYOBRequest(cx, controller, view));
        if (!request)
            return false;
        byobRequest = ObjectValue(*request);
        controller->setFixedSlot(ByteControllerSlot_BYOBRequest, byobRequest);
    }

    // Step 3: Return this.[[byobRequest]].
    args.rval().set(byobRequest);
    return true;
}

static bool
ReadableByteStreamController_byobRequest(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If IsReadableByteStreamController(this) is false, throw a TypeError
    //         exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableByteStreamController>,
                                ReadableByteStreamController_byobRequest_impl>(cx, args);
}

// Streams spec, 3.10.4.2. get desiredSize
// Combined with 3.8.4.1 above.

static bool
ReadableByteStreamController_desiredSize(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableByteStreamController(this) is false, throw a
    //         TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableByteStreamController>,
                                ReadableStreamController_desiredSize_impl>(cx, args);
}

static MOZ_MUST_USE bool
ReadableByteStreamControllerClose(JSContext* cx, Handle<ReadableByteStreamController*> controller);

// Streams spec, 3.10.4.3. close()
static MOZ_MUST_USE bool
ReadableByteStreamController_close_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &args.thisv().toObject().as<ReadableByteStreamController>();

    // Steps 2-3.
    if (!VerifyControllerStateForClosing(cx, controller))
        return false;

    // Step 4: Perform ? ReadableByteStreamControllerClose(this).
    if (!ReadableByteStreamControllerClose(cx, controller))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
ReadableByteStreamController_close(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableByteStreamController(this) is false, throw a
    //         TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableByteStreamController>,
                                ReadableByteStreamController_close_impl>(cx, args);
}

static MOZ_MUST_USE bool
ReadableByteStreamControllerEnqueue(JSContext* cx,
                                    Handle<ReadableByteStreamController*> controller,
                                    HandleObject chunk);

// Streams spec, 3.10.4.4. enqueue ( chunk )
static MOZ_MUST_USE bool
ReadableByteStreamController_enqueue_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &args.thisv().toObject().as<ReadableByteStreamController>();
    HandleValue chunkVal = args.get(0);

    // Step 2: If this.[[closeRequested]] is true, throw a TypeError exception.
    if (ControllerFlags(controller) & ControllerFlag_CloseRequested) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_CLOSED, "enqueue");
        return false;
    }

    // Step 3: If this.[[controlledReadableStream]].[[state]] is not "readable",
    //         throw a TypeError exception.
    if (!StreamFromController(controller)->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE, "enqueue");
        return false;
    }

    // Step 4: If Type(chunk) is not Object, throw a TypeError exception.
    // Step 5: If chunk does not have a [[ViewedArrayBuffer]] internal slot,
    //         throw a TypeError exception.
    if (!chunkVal.isObject() || !JS_IsArrayBufferViewObject(&chunkVal.toObject())) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLEBYTESTREAMCONTROLLER_BAD_CHUNK,
                                  "ReadableByteStreamController#enqueue");
        return false;
    }
    RootedObject chunk(cx, &chunkVal.toObject());

    // Step 6: Return ! ReadableByteStreamControllerEnqueue(this, chunk).
    if (!ReadableByteStreamControllerEnqueue(cx, controller, chunk))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
ReadableByteStreamController_enqueue(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableByteStreamController(this) is false, throw a
    //         TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableByteStreamController>,
                                ReadableByteStreamController_enqueue_impl>(cx, args);
}

// Streams spec, 3.10.4.5. error ( e )
static MOZ_MUST_USE bool
ReadableByteStreamController_error_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &args.thisv().toObject().as<ReadableByteStreamController>();
    HandleValue e = args.get(0);

    // Step 2: Let stream be this.[[controlledReadableStream]].
    // Step 3: If stream.[[state]] is not "readable", throw a TypeError exception.
    if (!StreamFromController(controller)->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE, "error");
        return false;
    }

    // Step 4: Perform ! ReadableByteStreamControllerError(this, e).
    if (!ReadableStreamControllerError(cx, controller, e))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
ReadableByteStreamController_error(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableByteStreamController(this) is false, throw a
    //         TypeError exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableByteStreamController>,
                                ReadableByteStreamController_error_impl>(cx, args);
}

static const JSPropertySpec ReadableByteStreamController_properties[] = {
    JS_PSG("byobRequest", ReadableByteStreamController_byobRequest, 0),
    JS_PSG("desiredSize", ReadableByteStreamController_desiredSize, 0),
    JS_PS_END
};

static const JSFunctionSpec ReadableByteStreamController_methods[] = {
    JS_FN("close",      ReadableByteStreamController_close,     0, 0),
    JS_FN("enqueue",    ReadableByteStreamController_enqueue,   1, 0),
    JS_FN("error",      ReadableByteStreamController_error,     1, 0),
    JS_FS_END
};

static void
ReadableByteStreamControllerFinalize(FreeOp* fop, JSObject* obj)
{
    ReadableByteStreamController& controller = obj->as<ReadableByteStreamController>();

    if (controller.getFixedSlot(ControllerSlot_Flags).isUndefined())
        return;

    uint32_t flags = ControllerFlags(&controller);
    if (!(flags & ControllerFlag_ExternalSource))
        return;

    uint8_t embeddingFlags = flags >> ControllerEmbeddingFlagsOffset;

    void* underlyingSource = controller.getFixedSlot(ControllerSlot_UnderlyingSource).toPrivate();
    obj->runtimeFromAnyThread()->readableStreamFinalizeCallback(underlyingSource, embeddingFlags);
}

static const ClassOps ReadableByteStreamControllerClassOps = {
    nullptr,        /* addProperty */
    nullptr,        /* delProperty */
    nullptr,        /* getProperty */
    nullptr,        /* setProperty */
    nullptr,        /* enumerate */
    nullptr,        /* resolve */
    nullptr,        /* mayResolve */
    ReadableByteStreamControllerFinalize,
    nullptr,        /* call        */
    nullptr,        /* hasInstance */
    nullptr,        /* construct   */
    nullptr,        /* trace   */
};

CLASS_SPEC(ReadableByteStreamController, 0, 9, 0,
           JSCLASS_BACKGROUND_FINALIZE, &ReadableByteStreamControllerClassOps);

// Streams spec, 3.10.5.1. [[PullSteps]] ()
// Unified with 3.8.5.1 above.

static MOZ_MUST_USE bool
ReadableByteStreamControllerHandleQueueDrain(JSContext* cx, HandleNativeObject controller);

// Streams spec, 3.10.5.2. [[PullSteps]] ()
static JSObject*
ReadableByteStreamControllerPullSteps(JSContext* cx, HandleNativeObject controller)
{
    // Step 1: Let stream be this.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: MOZ_ASSERT: ! ReadableStreamHasDefaultReader(stream) is true.
    MOZ_ASSERT(ReadableStreamHasDefaultReader(stream));

    RootedValue val(cx);
    // Step 3: If this.[[queueTotalSize]] > 0,
    double queueTotalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    if (queueTotalSize > 0) {
        // Step 3.a: MOZ_ASSERT: ! ReadableStreamGetNumReadRequests(_stream_) is 0.
        MOZ_ASSERT(ReadableStreamGetNumReadRequests(stream) == 0);

        RootedObject view(cx);

        if (stream->mode() == JS::ReadableStreamMode::ExternalSource) {
            val = controller->getFixedSlot(ControllerSlot_UnderlyingSource);
            void* underlyingSource = val.toPrivate();

            view = JS_NewUint8Array(cx, queueTotalSize);
            if (!view)
                return nullptr;

            size_t bytesWritten = 0;
            {
                JS::AutoCheckCannotGC noGC(cx);
                bool dummy;
                void* buffer = JS_GetArrayBufferViewData(view, &dummy, noGC);
                auto cb = cx->runtime()->readableStreamWriteIntoReadRequestCallback;
                MOZ_ASSERT(cb);
                // TODO: use bytesWritten to correctly update the request's state.
                cb(cx, stream, underlyingSource, stream->embeddingFlags(), buffer,
                   queueTotalSize, &bytesWritten);
            }

            if (!stream->readable()) {
                // The callback settled the stream itself while filling the view:
                // end of stream closes it, an I/O failure errors it. Either way
                // the pending read request has already been settled and
                // HandleQueueDrain would assert on the stream state, so report
                // the settled outcome instead of fulfilling a second time.
                if (stream->errored()) {
                    RootedValue storedError(cx, stream->getFixedSlot(StreamSlot_StoredError));
                    return PromiseObject::unforgeableReject(cx, storedError);
                }

                RootedObject iterResult(cx, CreateIterResultObject(cx, UndefinedHandleValue, true));
                if (!iterResult)
                    return nullptr;
                RootedValue iterResultVal(cx, ObjectValue(*iterResult));
                return PromiseObject::unforgeableResolve(cx, iterResultVal);
            }

            queueTotalSize = queueTotalSize - bytesWritten;
            if (queueTotalSize < 0)
                queueTotalSize = 0;
        } else {
            // Step 3.b: Let entry be the first element of this.[[queue]].
            // Step 3.c: Remove entry from this.[[queue]], shifting all other elements
            //           downward (so that the second becomes the first, and so on).
            val = controller->getFixedSlot(QueueContainerSlot_Queue);
            RootedNativeObject queue(cx, &val.toObject().as<NativeObject>());
            Rooted<ByteStreamChunk*> entry(cx, ShiftFromList<ByteStreamChunk>(cx, queue));
            MOZ_ASSERT(entry);

            queueTotalSize = queueTotalSize - entry->byteLength();

            // Step 3.f: Let view be ! Construct(%Uint8Array%, « entry.[[buffer]],
            //                                   entry.[[byteOffset]], entry.[[byteLength]] »).
            // (reordered)
            RootedObject buffer(cx, entry->buffer());

            uint32_t byteOffset = entry->byteOffset();
            view = JS_NewUint8ArrayWithBuffer(cx, buffer, byteOffset, entry->byteLength());
            if (!view)
                return nullptr;
        }

        // Step 3.d: Set this.[[queueTotalSize]] to
        //           this.[[queueTotalSize]] − entry.[[byteLength]].
        // (reordered)
        controller->setFixedSlot(QueueContainerSlot_TotalSize, Int32Value(queueTotalSize));

        // Step 3.e: Perform ! ReadableByteStreamControllerHandleQueueDrain(this).
        // (reordered)
        if (!ReadableByteStreamControllerHandleQueueDrain(cx, controller))
            return nullptr;

        // Step 3.g: Return a promise resolved with ! CreateIterResultObject(view, false).
        val.setObject(*view);
        RootedObject iterResult(cx, CreateIterResultObject(cx, val, false));
        if (!iterResult)
            return nullptr;
        val.setObject(*iterResult);

        return PromiseObject::unforgeableResolve(cx, val);
    }

    // Step 4: Let autoAllocateChunkSize be this.[[autoAllocateChunkSize]].
    val = controller->getFixedSlot(ByteControllerSlot_AutoAllocateSize);

    // Step 5: If autoAllocateChunkSize is not undefined,
    if (!val.isUndefined()) {
        double autoAllocateChunkSize = val.toNumber();

        // Step 5.a: Let buffer be Construct(%ArrayBuffer%, « autoAllocateChunkSize »).
        RootedObject bufferObj(cx, JS_NewArrayBuffer(cx, autoAllocateChunkSize));

        // Step 5.b: If buffer is an abrupt completion,
        //           return a promise rejected with buffer.[[Value]].
        if (!bufferObj)
            return PromiseRejectedWithPendingError(cx);

        RootedArrayBufferObject buffer(cx, &bufferObj->as<ArrayBufferObject>());

        // Step 5.c: Let pullIntoDescriptor be Record {[[buffer]]: buffer.[[Value]],
        //                                             [[byteOffset]]: 0,
        //                                             [[byteLength]]: autoAllocateChunkSize,
        //                                             [[bytesFilled]]: 0, [[elementSize]]: 1,
        //                                             [[ctor]]: %Uint8Array%,
        //                                             [[readerType]]: `"default"`}.
        RootedObject pullIntoDescriptor(cx);
        pullIntoDescriptor = PullIntoDescriptor::create(cx, buffer, 0,
                                                        autoAllocateChunkSize, 0, 1,
                                                        nullptr,
                                                        ReaderType_Default);
        if (!pullIntoDescriptor)
            return PromiseRejectedWithPendingError(cx);

        // Step 5.d: Append pullIntoDescriptor as the last element of this.[[pendingPullIntos]].
        val = controller->getFixedSlot(ByteControllerSlot_PendingPullIntos);
        RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
        val = ObjectValue(*pullIntoDescriptor);
        if (!AppendToList(cx, pendingPullIntos, val))
            return nullptr;
    }

    // Step 6: Let promise be ! ReadableStreamAddReadRequest(stream).
    Rooted<PromiseObject*> promise(cx, ReadableStreamAddReadRequest(cx, stream));
    if (!promise)
        return nullptr;

    // Step 7: Perform ! ReadableByteStreamControllerCallPullIfNeeded(this).
    if (!ReadableStreamControllerCallPullIfNeeded(cx, controller))
        return nullptr;

    // Step 8: Return promise.
    return promise;
}

/**
 * Unified implementation of ReadableStream controllers' [[PullSteps]] internal
 * methods.
 * Streams spec, 3.8.5.2. [[PullSteps]] ()
 * and
 * Streams spec, 3.10.5.2. [[PullSteps]] ()
 */
static MOZ_MUST_USE JSObject*
ReadableStreamControllerPullSteps(JSContext* cx, HandleNativeObject controller)
{
    MOZ_ASSERT(IsReadableStreamController(controller));

    if (controller->is<ReadableStreamDefaultController>())
        return ReadableStreamDefaultControllerPullSteps(cx, controller);

    return ReadableByteStreamControllerPullSteps(cx, controller);
}


static MOZ_MUST_USE ReadableStreamBYOBRequest*
CreateReadableStreamBYOBRequest(JSContext* cx, Handle<ReadableByteStreamController*> controller,
                                HandleObject view)
{
    MOZ_ASSERT(controller);
    MOZ_ASSERT(JS_IsArrayBufferViewObject(view));

    Rooted<ReadableStreamBYOBRequest*> request(cx);
    request = NewBuiltinClassInstance<ReadableStreamBYOBRequest>(cx);
    if (!request)
        return nullptr;

  // Step 1: Set this.[[associatedReadableByteStreamController]] to controller.
  request->setFixedSlot(BYOBRequestSlot_Controller, ObjectValue(*controller));

  // Step 2: Set this.[[view]] to view.
  request->setFixedSlot(BYOBRequestSlot_View, ObjectValue(*view));

  return request;
}

bool
ReadableStreamBYOBRequest::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_CONSTRUCTOR,
                              "ReadableStreamBYOBRequest");
    return false;
}

// Streams spec, 3.11.4.1 get view
static MOZ_MUST_USE bool
ReadableStreamBYOBRequest_view_impl(JSContext* cx, const CallArgs& args)
{
    // Step 2: Return this.[[view]].
    NativeObject* request = &args.thisv().toObject().as<NativeObject>();
    args.rval().set(request->getFixedSlot(BYOBRequestSlot_View));
    return true;
}

static bool
ReadableStreamBYOBRequest_view(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamBYOBRequest(this) is false, throw a TypeError
    //         exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamBYOBRequest>,
                                ReadableStreamBYOBRequest_view_impl>(cx, args);
}

static MOZ_MUST_USE bool
ReadableByteStreamControllerRespond(JSContext* cx,
                                    Handle<ReadableByteStreamController*> controller,
                                    HandleValue bytesWrittenVal);

// Streams spec, 3.11.4.2. respond ( bytesWritten )
static MOZ_MUST_USE bool
ReadableStreamBYOBRequest_respond_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStreamBYOBRequest*> request(cx);
    request = &args.thisv().toObject().as<ReadableStreamBYOBRequest>();
    HandleValue bytesWritten = args.get(0);

    // Step 2: If this.[[associatedReadableByteStreamController]] is undefined,
    //         throw a TypeError exception.
    RootedValue controllerVal(cx, request->getFixedSlot(BYOBRequestSlot_Controller));
    if (controllerVal.isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMBYOBREQUEST_NO_CONTROLLER, "respond");
        return false;
    }

    // Step 3: Return ?
    // ReadableByteStreamControllerRespond(this.[[associatedReadableByteStreamController]],
    //                                     bytesWritten).
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &controllerVal.toObject().as<ReadableByteStreamController>();

    if (!ReadableByteStreamControllerRespond(cx, controller, bytesWritten))
        return false;

    args.rval().setUndefined();
    return true;
}

static bool
ReadableStreamBYOBRequest_respond(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamBYOBRequest(this) is false, throw a TypeError
    //         exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamBYOBRequest>,
                                ReadableStreamBYOBRequest_respond_impl>(cx, args);
}

static MOZ_MUST_USE bool
ReadableByteStreamControllerRespondWithNewView(JSContext* cx,
                                               Handle<ReadableByteStreamController*> controller,
                                               HandleObject view);

// Streams spec, 3.11.4.3. respondWithNewView ( view )
static MOZ_MUST_USE bool
ReadableStreamBYOBRequest_respondWithNewView_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<ReadableStreamBYOBRequest*> request(cx);
    request = &args.thisv().toObject().as<ReadableStreamBYOBRequest>();
    HandleValue viewVal = args.get(0);

    // Step 2: If this.[[associatedReadableByteStreamController]] is undefined,
    //         throw a TypeError exception.
    RootedValue controllerVal(cx, request->getFixedSlot(BYOBRequestSlot_Controller));
    if (controllerVal.isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMBYOBREQUEST_NO_CONTROLLER, "respondWithNewView");
        return false;
    }

    // Step 3: If Type(chunk) is not Object, throw a TypeError exception.
    // Step 4: If view does not have a [[ViewedArrayBuffer]] internal slot, throw
    //         a TypeError exception.
    if (!viewVal.isObject() || !JS_IsArrayBufferViewObject(&viewVal.toObject())) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLEBYTESTREAMCONTROLLER_BAD_CHUNK,
                                  "ReadableStreamBYOBRequest#respondWithNewView");
        return false;
    }

    // Step 5: Return ?
    // ReadableByteStreamControllerRespondWithNewView(this.[[associatedReadableByteStreamController]],
    //                                                view).
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &controllerVal.toObject().as<ReadableByteStreamController>();
    RootedObject view(cx, &viewVal.toObject());

    if (!ReadableByteStreamControllerRespondWithNewView(cx, controller, view))
        return false;

    args.rval().setUndefined();
    return true;
}

static bool
ReadableStreamBYOBRequest_respondWithNewView(JSContext* cx, unsigned argc, Value* vp)
{
    // Step 1: If ! IsReadableStreamBYOBRequest(this) is false, throw a TypeError
    //         exception.
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<ReadableStreamBYOBRequest>,
                                ReadableStreamBYOBRequest_respondWithNewView_impl>(cx, args);
}

static const JSPropertySpec ReadableStreamBYOBRequest_properties[] = {
    JS_PSG("view", ReadableStreamBYOBRequest_view, 0),
    JS_PS_END
};

static const JSFunctionSpec ReadableStreamBYOBRequest_methods[] = {
    JS_FN("respond",            ReadableStreamBYOBRequest_respond,            1, 0),
    JS_FN("respondWithNewView", ReadableStreamBYOBRequest_respondWithNewView, 1, 0),
    JS_FS_END
};

CLASS_SPEC(ReadableStreamBYOBRequest, 0, 2, 0, 0, JS_NULL_CLASS_OPS);

// Streams spec, 3.12.1. IsReadableStreamBYOBRequest ( x )
// Implemented via is<ReadableStreamBYOBRequest>()

// Streams spec, 3.12.2. IsReadableByteStreamController ( x )
// Implemented via is<ReadableByteStreamController>()

// Streams spec, 3.12.3. ReadableByteStreamControllerCallPullIfNeeded ( controller )
// Unified with 3.9.2 above.

static void
ReadableByteStreamControllerInvalidateBYOBRequest(NativeObject* controller);

// Streams spec, 3.12.4. ReadableByteStreamControllerClearPendingPullIntos ( controller )
static MOZ_MUST_USE bool
ReadableByteStreamControllerClearPendingPullIntos(JSContext* cx, HandleNativeObject controller)
{
    MOZ_ASSERT(controller->is<ReadableByteStreamController>());

    // Step 1: Perform ! ReadableByteStreamControllerInvalidateBYOBRequest(controller).
    ReadableByteStreamControllerInvalidateBYOBRequest(controller);

    // Step 2: Set controller.[[pendingPullIntos]] to a new empty List.
    return SetNewList(cx, controller, ByteControllerSlot_PendingPullIntos);
}

// Streams spec, 3.12.5. ReadableByteStreamControllerClose ( controller )
static MOZ_MUST_USE bool
ReadableByteStreamControllerClose(JSContext* cx, Handle<ReadableByteStreamController*> controller)
{
    // Step 1: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: Assert: controller.[[closeRequested]] is false.
    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_CloseRequested));

    // Step 3: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // Step 4: If controller.[[queueTotalSize]] > 0,
    double queueTotalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    if (queueTotalSize > 0) {
        // Step a: Set controller.[[closeRequested]] to true.
        AddControllerFlags(controller, ControllerFlag_CloseRequested);

        // Step b: Return
        return true;
    }

    // Step 5: If controller.[[pendingPullIntos]] is not empty,
    RootedValue val(cx, controller->getFixedSlot(ByteControllerSlot_PendingPullIntos));
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
    if (pendingPullIntos->getDenseInitializedLength() != 0) {
        // Step a: Let firstPendingPullInto be the first element of
        //         controller.[[pendingPullIntos]].
        Rooted<PullIntoDescriptor*> firstPendingPullInto(cx);
        firstPendingPullInto = PeekList<PullIntoDescriptor>(pendingPullIntos);

        // Step b: If firstPendingPullInto.[[bytesFilled]] > 0,
        if (firstPendingPullInto->bytesFilled() > 0) {
            // Step i: Let e be a new TypeError exception. {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_READABLEBYTESTREAMCONTROLLER_CLOSE_PENDING_PULL);
            RootedValue e(cx);
            // Not much we can do about uncatchable exceptions, just bail.
            if (!cx->getPendingException(&e))
                return false;
            // Step ii: Perform ! ReadableByteStreamControllerError(controller, e).
            if (!ReadableStreamControllerError(cx, controller, e))
                return false;

            // Step iii: Throw e.
            return false;
        }
    }

    // Step 6: Perform ! ReadableStreamClose(stream).
    return ReadableStreamCloseInternal(cx, stream);
}

static MOZ_MUST_USE JSObject*
ReadableByteStreamControllerConvertPullIntoDescriptor(JSContext* cx,
                                                      Handle<PullIntoDescriptor*> pullIntoDescriptor);

// Streams spec, 3.12.6. ReadableByteStreamControllerCommitPullIntoDescriptor ( stream, pullIntoDescriptor )
static MOZ_MUST_USE bool
ReadableByteStreamControllerCommitPullIntoDescriptor(JSContext* cx, Handle<ReadableStream*> stream,
                                                     Handle<PullIntoDescriptor*> pullIntoDescriptor)
{
    // Step 1: MOZ_ASSERT: stream.[[state]] is not "errored".
    MOZ_ASSERT(!stream->errored());

    // Step 2: Let done be false.
    bool done = false;

    // Step 3: If stream.[[state]] is "closed",
    if (stream->closed()) {
        // Step a: MOZ_ASSERT: pullIntoDescriptor.[[bytesFilled]] is 0.
        MOZ_ASSERT(pullIntoDescriptor->bytesFilled() == 0);

        // Step b: Set done to true.
        done = true;
    }

    // Step 4: Let filledView be
    //         ! ReadableByteStreamControllerConvertPullIntoDescriptor(pullIntoDescriptor).
    RootedObject filledView(cx);
    filledView = ReadableByteStreamControllerConvertPullIntoDescriptor(cx, pullIntoDescriptor);
    if (!filledView)
        return false;

    // Step 5: If pullIntoDescriptor.[[readerType]] is "default",
    uint32_t readerType = pullIntoDescriptor->readerType();
    RootedValue filledViewVal(cx, ObjectValue(*filledView));
    if (readerType == ReaderType_Default) {
        // Step a: Perform ! ReadableStreamFulfillReadRequest(stream, filledView, done).
        if (!ReadableStreamFulfillReadOrReadIntoRequest(cx, stream, filledViewVal, done))
            return false;
    } else {
        // Step 6: Otherwise,
        // Step a: MOZ_ASSERT: pullIntoDescriptor.[[readerType]] is "byob".
        MOZ_ASSERT(readerType == ReaderType_BYOB);

        // Step b: Perform ! ReadableStreamFulfillReadIntoRequest(stream, filledView, done).
        if (!ReadableStreamFulfillReadOrReadIntoRequest(cx, stream, filledViewVal, done))
            return false;
    }

    return true;
}

// Streams spec, 3.12.7. ReadableByteStreamControllerConvertPullIntoDescriptor ( pullIntoDescriptor )
static MOZ_MUST_USE JSObject*
ReadableByteStreamControllerConvertPullIntoDescriptor(JSContext* cx,
                                                      Handle<PullIntoDescriptor*> pullIntoDescriptor)
{
    // Step 1: Let bytesFilled be pullIntoDescriptor.[[bytesFilled]].
    uint32_t bytesFilled = pullIntoDescriptor->bytesFilled();

    // Step 2: Let elementSize be pullIntoDescriptor.[[elementSize]].
    uint32_t elementSize = pullIntoDescriptor->elementSize();

    // Step 3: Assert: bytesFilled <= pullIntoDescriptor.[[byteLength]].
    MOZ_ASSERT(bytesFilled <= pullIntoDescriptor->byteLength());

    // Step 4: Assert: bytesFilled mod elementSize is 0.
    MOZ_ASSERT(bytesFilled % elementSize == 0);

    // Step 5: Return ! Construct(pullIntoDescriptor.[[ctor]],
    //                            pullIntoDescriptor.[[buffer]],
    //                            pullIntoDescriptor.[[byteOffset]],
    //                            bytesFilled / elementSize).
    RootedObject ctor(cx, pullIntoDescriptor->ctor());
    if (!ctor) {
        if (!GetBuiltinConstructor(cx, JSProto_Uint8Array, &ctor))
            return nullptr;
    }
    RootedObject buffer(cx, pullIntoDescriptor->buffer());
    uint32_t byteOffset = pullIntoDescriptor->byteOffset();
    FixedConstructArgs<3> args(cx);
    args[0].setObject(*buffer);
    args[1].setInt32(byteOffset);
    args[2].setInt32(bytesFilled / elementSize);
    return JS_New(cx, ctor, args);
}

static MOZ_MUST_USE bool
ReadableByteStreamControllerEnqueueChunkToQueue(JSContext* cx,
                                                Handle<ReadableByteStreamController*> controller,
                                                HandleObject buffer, uint32_t byteOffset,
                                                uint32_t byteLength);

static MOZ_MUST_USE ArrayBufferObject*
TransferArrayBuffer(JSContext* cx, HandleObject buffer);

static MOZ_MUST_USE bool
ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(JSContext* cx,
                                                                 Handle<ReadableByteStreamController*> controller);

// Streams spec, 3.12.8. ReadableByteStreamControllerEnqueue ( controller, chunk )
static MOZ_MUST_USE bool
ReadableByteStreamControllerEnqueue(JSContext* cx,
                                    Handle<ReadableByteStreamController*> controller,
                                    HandleObject chunk)
{
    // Step 1: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: Assert: controller.[[closeRequested]] is false.
    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_CloseRequested));

    // Step 3: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // To make enqueuing chunks via JSAPI nicer, we want to be able to deal
    // with ArrayBuffer objects in addition to ArrayBuffer views here.
    // This cannot happen when enqueuing happens via
    // ReadableByteStreamController_enqueue because that throws if invoked
    // with anything but an ArrayBuffer view.

    Rooted<ArrayBufferObject*> buffer(cx);
    uint32_t byteOffset;
    uint32_t byteLength;

    if (chunk->is<ArrayBufferObject>()) {
        // Steps 4-6 for ArrayBuffer objects.
        buffer = &chunk->as<ArrayBufferObject>();
        byteOffset = 0;
        byteLength = buffer->byteLength();
    } else {
        // Step 4: Let buffer be chunk.[[ViewedArrayBuffer]].
        bool dummy;
        JSObject* bufferObj = JS_GetArrayBufferViewBuffer(cx, chunk, &dummy);
        if (!bufferObj)
            return false;
        buffer = &bufferObj->as<ArrayBufferObject>();

        // Step 5: Let byteOffset be chunk.[[ByteOffset]].
        byteOffset = JS_GetArrayBufferViewByteOffset(chunk);

        // Step 6: Let byteLength be chunk.[[ByteLength]].
        byteLength = JS_GetArrayBufferViewByteLength(chunk);
    }

    // Step 7: Let transferredBuffer be ! TransferArrayBuffer(buffer).
    RootedArrayBufferObject transferredBuffer(cx, TransferArrayBuffer(cx, buffer));
    if (!transferredBuffer)
        return false;

    // Step 8: If ! ReadableStreamHasDefaultReader(stream) is true
    if (ReadableStreamHasDefaultReader(stream)) {
        // Step a: If ! ReadableStreamGetNumReadRequests(stream) is 0,
        if (ReadableStreamGetNumReadRequests(stream) == 0) {
            // Step i: Perform
            //         ! ReadableByteStreamControllerEnqueueChunkToQueue(controller,
            //                                                           transferredBuffer,
            //                                                           byteOffset,
            //                                                           byteLength).
            if (!ReadableByteStreamControllerEnqueueChunkToQueue(cx, controller, transferredBuffer,
                                                                 byteOffset, byteLength))
            {
                return false;
            }
        } else {
            // Step b: Otherwise,
            // Step i: Assert: controller.[[queue]] is empty.
#if DEBUG
            RootedValue val(cx, controller->getFixedSlot(QueueContainerSlot_Queue));
            RootedNativeObject queue(cx, &val.toObject().as<NativeObject>());
            MOZ_ASSERT(queue->getDenseInitializedLength() == 0);
#endif // DEBUG

            // Step ii: Let transferredView be
            //          ! Construct(%Uint8Array%, transferredBuffer, byteOffset, byteLength).
            RootedObject transferredView(cx, JS_NewUint8ArrayWithBuffer(cx, transferredBuffer,
                                                                        byteOffset, byteLength));
            if (!transferredView)
                return false;

            // Step iii: Perform ! ReadableStreamFulfillReadRequest(stream, transferredView, false).
            RootedValue chunk(cx, ObjectValue(*transferredView));
            if (!ReadableStreamFulfillReadOrReadIntoRequest(cx, stream, chunk, false))
                return false;
        }
    } else if (ReadableStreamHasBYOBReader(stream)) {
        // Step 9: Otherwise,
        // Step a: If ! ReadableStreamHasBYOBReader(stream) is true,
        // Step i: Perform
        //         ! ReadableByteStreamControllerEnqueueChunkToQueue(controller,
        //                                                           transferredBuffer,
        //                                                           byteOffset,
        //                                                           byteLength).
        if (!ReadableByteStreamControllerEnqueueChunkToQueue(cx, controller, transferredBuffer,
                                                             byteOffset, byteLength))
        {
            return false;
        }

        // Step ii: Perform ! ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(controller).
        if (!ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(cx, controller))
            return false;
    } else {
        // Step b: Otherwise,
        // Step i: Assert: ! IsReadableStreamLocked(stream) is false.
        MOZ_ASSERT(!stream->locked());

        // Step ii: Perform
        //          ! ReadableByteStreamControllerEnqueueChunkToQueue(controller,
        //                                                            transferredBuffer,
        //                                                            byteOffset,
        //                                                            byteLength).
        if (!ReadableByteStreamControllerEnqueueChunkToQueue(cx, controller, transferredBuffer,
                                                            byteOffset, byteLength))
        {
            return false;
        }
    }

    return true;
}

// Streams spec, 3.12.9.
// ReadableByteStreamControllerEnqueueChunkToQueue ( controller, buffer,
//                                                   byteOffset, byteLength )
static MOZ_MUST_USE bool
ReadableByteStreamControllerEnqueueChunkToQueue(JSContext* cx,
                                                Handle<ReadableByteStreamController*> controller,
                                                HandleObject buffer, uint32_t byteOffset,
                                                uint32_t byteLength)
{
    MOZ_ASSERT(controller->is<ReadableByteStreamController>(), "must operate on ReadableByteStreamController");

    // Step 1: Append Record {[[buffer]]: buffer,
    //                        [[byteOffset]]: byteOffset,
    //                        [[byteLength]]: byteLength}
    //         as the last element of controller.[[queue]].
    RootedValue val(cx, controller->getFixedSlot(QueueContainerSlot_Queue));
    RootedNativeObject queue(cx, &val.toObject().as<NativeObject>());

    Rooted<ByteStreamChunk*> chunk(cx);
    chunk = ByteStreamChunk::create(cx, buffer, byteOffset, byteLength);
    if (!chunk)
        return false;

    RootedValue chunkVal(cx, ObjectValue(*chunk));
    if (!AppendToList(cx, queue, chunkVal))
        return false;

    // Step 2: Add byteLength to controller.[[queueTotalSize]].
    double queueTotalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    controller->setFixedSlot(QueueContainerSlot_TotalSize,
                             NumberValue(queueTotalSize + byteLength));

    return true;
}

// Streams spec, 3.12.10. ReadableByteStreamControllerError ( controller, e )
// Unified with 3.9.6 above.

// Streams spec, 3.12.11. ReadableByteStreamControllerFillHeadPullIntoDescriptor ( controler, size, pullIntoDescriptor )
static void
ReadableByteStreamControllerFillHeadPullIntoDescriptor(ReadableByteStreamController* controller, uint32_t size,
                                                       Handle<PullIntoDescriptor*> pullIntoDescriptor)
{
    // Step 1: Assert: either controller.[[pendingPullIntos]] is empty, or the
    //         first element of controller.[[pendingPullIntos]] is pullIntoDescriptor.
#if DEBUG
    Value val = controller->getFixedSlot(ByteControllerSlot_PendingPullIntos);
    NativeObject* pendingPullIntos = &val.toObject().as<NativeObject>();
    MOZ_ASSERT(pendingPullIntos->getDenseInitializedLength() == 0 ||
               &pendingPullIntos->getDenseElement(0).toObject() == pullIntoDescriptor);
#endif // DEBUG

    // Step 2: Perform ! ReadableByteStreamControllerInvalidateBYOBRequest(controller).
    ReadableByteStreamControllerInvalidateBYOBRequest(controller);

    // Step 3: Set pullIntoDescriptor.[[bytesFilled]] to pullIntoDescriptor.[[bytesFilled]] + size.
    pullIntoDescriptor->setBytesFilled(pullIntoDescriptor->bytesFilled() + size);
}

// Streams spec, 3.12.12. ReadableByteStreamControllerFillPullIntoDescriptorFromQueue ( controller, pullIntoDescriptor )
static MOZ_MUST_USE bool
ReadableByteStreamControllerFillPullIntoDescriptorFromQueue(JSContext* cx,
                                                            Handle<ReadableByteStreamController*> controller,
                                                            Handle<PullIntoDescriptor*> pullIntoDescriptor,
                                                            bool* ready)
{
    *ready = false;

    // Step 1: Let elementSize be pullIntoDescriptor.[[elementSize]].
    uint32_t elementSize = pullIntoDescriptor->elementSize();

    // Step 2: Let currentAlignedBytes be pullIntoDescriptor.[[bytesFilled]] −
    //         (pullIntoDescriptor.[[bytesFilled]] mod elementSize).
    uint32_t bytesFilled = pullIntoDescriptor->bytesFilled();
    uint32_t currentAlignedBytes = bytesFilled - (bytesFilled % elementSize);

    // Step 3: Let maxBytesToCopy be min(controller.[[queueTotalSize]],
    //         pullIntoDescriptor.[[byteLength]] − pullIntoDescriptor.[[bytesFilled]]).
    uint32_t byteLength = pullIntoDescriptor->byteLength();

    // The queue size could be negative or overflow uint32_t. We cannot
    // validly have a maxBytesToCopy value that'd overflow uint32_t, though,
    // so just clamp to that.
    Value sizeVal = controller->getFixedSlot(QueueContainerSlot_TotalSize);
    uint32_t queueTotalSize = JS::ToUint32(sizeVal.toNumber());
    uint32_t maxBytesToCopy = std::min(queueTotalSize, byteLength - bytesFilled);

    // Step 4: Let maxBytesFilled be pullIntoDescriptor.[[bytesFilled]] + maxBytesToCopy.
    uint32_t maxBytesFilled = bytesFilled + maxBytesToCopy;

    // Step 5: Let maxAlignedBytes be maxBytesFilled − (maxBytesFilled mod elementSize).
    uint32_t maxAlignedBytes = maxBytesFilled - (maxBytesFilled % elementSize);

    // Step 6: Let totalBytesToCopyRemaining be maxBytesToCopy.
    uint32_t totalBytesToCopyRemaining = maxBytesToCopy;

    // Step 7: Let ready be false (implicit).

    // Step 8: If maxAlignedBytes > currentAlignedBytes,
    if (maxAlignedBytes > currentAlignedBytes) {
        // Step a: Set totalBytesToCopyRemaining to maxAlignedBytes −
        //         pullIntoDescriptor.[[bytesFilled]].
        totalBytesToCopyRemaining = maxAlignedBytes - bytesFilled;

        // Step b: Let ready be true.
        *ready = true;
    }

    if (ControllerFlags(controller) & ControllerFlag_ExternalSource) {
        // TODO: it probably makes sense to eagerly drain the underlying source.
        // We have a buffer lying around anyway, whereas the source might be
        // able to free or reuse buffers once their content is copied into
        // our buffer.
        if (!ready)
            return true;

        Value val = controller->getFixedSlot(ControllerSlot_UnderlyingSource);
        void* underlyingSource = val.toPrivate();

        RootedArrayBufferObject targetBuffer(cx, pullIntoDescriptor->buffer());
        Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

        size_t bytesWritten;
        {
            JS::AutoCheckCannotGC noGC(cx);
            bool dummy;
            uint8_t* buffer = JS_GetArrayBufferData(targetBuffer, &dummy, noGC);
            buffer += bytesFilled;
            auto cb = cx->runtime()->readableStreamWriteIntoReadRequestCallback;
            MOZ_ASSERT(cb);
            cb(cx, stream, underlyingSource, stream->embeddingFlags(), buffer,
               totalBytesToCopyRemaining, &bytesWritten);
            pullIntoDescriptor->setBytesFilled(bytesFilled + bytesWritten);
        }

        queueTotalSize -= bytesWritten;
        controller->setFixedSlot(QueueContainerSlot_TotalSize, Int32Value(queueTotalSize));

        return true;
    }

    // Step 9: Let queue be controller.[[queue]].
    RootedValue val(cx, controller->getFixedSlot(QueueContainerSlot_Queue));
    RootedNativeObject queue(cx, &val.toObject().as<NativeObject>());

    // Step 10: Repeat the following steps while totalBytesToCopyRemaining > 0,
    Rooted<ByteStreamChunk*> headOfQueue(cx);
    while (totalBytesToCopyRemaining > 0) {
        MOZ_ASSERT(queue->getDenseInitializedLength() != 0);

        // Step a: Let headOfQueue be the first element of queue.
        headOfQueue = PeekList<ByteStreamChunk>(queue);

        // Step b: Let bytesToCopy be min(totalBytesToCopyRemaining,
        //                                headOfQueue.[[byteLength]]).
        uint32_t byteLength = headOfQueue->byteLength();
        uint32_t bytesToCopy = std::min(totalBytesToCopyRemaining, byteLength);

        // Step c: Let destStart be pullIntoDescriptor.[[byteOffset]] +
        //         pullIntoDescriptor.[[bytesFilled]].
        uint32_t destStart = pullIntoDescriptor->byteOffset() + bytesFilled;

        // Step d: Perform ! CopyDataBlockBytes(pullIntoDescriptor.[[buffer]].[[ArrayBufferData]],
        //                                      destStart,
        //                                      headOfQueue.[[buffer]].[[ArrayBufferData]],
        //                                      headOfQueue.[[byteOffset]],
        //                                      bytesToCopy).
        RootedArrayBufferObject sourceBuffer(cx, headOfQueue->buffer());
        uint32_t sourceOffset = headOfQueue->byteOffset();
        RootedArrayBufferObject targetBuffer(cx, pullIntoDescriptor->buffer());
        ArrayBufferObject::copyData(targetBuffer, destStart, sourceBuffer, sourceOffset,
                                    bytesToCopy);

        // Step e: If headOfQueue.[[byteLength]] is bytesToCopy,
        if (byteLength == bytesToCopy) {
            // Step i: Remove the first element of queue, shifting all other elements
            //         downward (so that the second becomes the first, and so on).
            headOfQueue = ShiftFromList<ByteStreamChunk>(cx, queue);
            MOZ_ASSERT(headOfQueue);
        } else {
            // Step f: Otherwise,
            // Step i: Set headOfQueue.[[byteOffset]] to headOfQueue.[[byteOffset]] +
            //         bytesToCopy.
            headOfQueue->SetByteOffset(sourceOffset + bytesToCopy);

            // Step ii: Set headOfQueue.[[byteLength]] to headOfQueue.[[byteLength]] −
            //          bytesToCopy.
            headOfQueue->SetByteLength(byteLength - bytesToCopy);
        }

        // Step g: Set controller.[[queueTotalSize]] to
        //         controller.[[queueTotalSize]] − bytesToCopy.
        queueTotalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
        queueTotalSize -= bytesToCopy;
        controller->setFixedSlot(QueueContainerSlot_TotalSize, NumberValue(queueTotalSize));

        // Step h: Perform ! ReadableByteStreamControllerFillHeadPullIntoDescriptor(controller,
        //                                                                          bytesToCopy,
        //                                                                          pullIntoDescriptor).
        ReadableByteStreamControllerFillHeadPullIntoDescriptor(controller, bytesToCopy,
                                                               pullIntoDescriptor);
        bytesFilled += bytesToCopy;
        MOZ_ASSERT(bytesFilled == pullIntoDescriptor->bytesFilled());

        // Step i: Set totalBytesToCopyRemaining to totalBytesToCopyRemaining − bytesToCopy.
        totalBytesToCopyRemaining -= bytesToCopy;
    }

    // Step 11: If ready is false,
    if (!*ready) {
        // Step a: Assert: controller.[[queueTotalSize]] is 0.
        MOZ_ASSERT(controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber() == 0);

        // Step b: Assert: pullIntoDescriptor.[[bytesFilled]] > 0.
        MOZ_ASSERT(bytesFilled > 0, "should have filled some bytes");

        // Step c: Assert: pullIntoDescriptor.[[bytesFilled]] <
        //         pullIntoDescriptor.[[elementSize]].
        MOZ_ASSERT(bytesFilled < elementSize);
    }

    // Step 12: Return ready.
    return true;
}

// Streams spec 3.12.13. ReadableByteStreamControllerGetDesiredSize ( controller )
// Unified with 3.9.8 above.

// Streams spec, 3.12.14. ReadableByteStreamControllerHandleQueueDrain ( controller )
static MOZ_MUST_USE bool
ReadableByteStreamControllerHandleQueueDrain(JSContext* cx, HandleNativeObject controller)
{
    MOZ_ASSERT(controller->is<ReadableByteStreamController>());

    // Step 1: Assert: controller.[[controlledReadableStream]].[[state]] is "readable".
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));
    MOZ_ASSERT(stream->readable());

    // Step 2: If controller.[[queueTotalSize]] is 0 and
    //         controller.[[closeRequested]] is true,
    double totalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    bool closeRequested = ControllerFlags(controller) & ControllerFlag_CloseRequested;
    if (totalSize == 0 && closeRequested) {
      // Step a: Perform ! ReadableStreamClose(controller.[[controlledReadableStream]]).
      return ReadableStreamCloseInternal(cx, stream);
    }

    // Step 3: Otherwise,
    // Step a: Perform ! ReadableByteStreamControllerCallPullIfNeeded(controller).
    return ReadableStreamControllerCallPullIfNeeded(cx, controller);
}

// Streams spec 3.12.15. ReadableByteStreamControllerInvalidateBYOBRequest ( controller )
static void
ReadableByteStreamControllerInvalidateBYOBRequest(NativeObject* controller)
{
    MOZ_ASSERT(controller->is<ReadableByteStreamController>());

    // Step 1: If controller.[[byobRequest]] is undefined, return.
    Value byobRequestVal = controller->getFixedSlot(ByteControllerSlot_BYOBRequest);
    if (byobRequestVal.isUndefined())
        return;

    NativeObject* byobRequest = &byobRequestVal.toObject().as<NativeObject>();
    // Step 2: Set controller.[[byobRequest]].[[associatedReadableByteStreamController]]
    //         to undefined.
    byobRequest->setFixedSlot(BYOBRequestSlot_Controller, UndefinedValue());

    // Step 3: Set controller.[[byobRequest]].[[view]] to undefined.
    byobRequest->setFixedSlot(BYOBRequestSlot_View, UndefinedValue());

    // Step 4: Set controller.[[byobRequest]] to undefined.
    controller->setFixedSlot(ByteControllerSlot_BYOBRequest, UndefinedValue());
}

static MOZ_MUST_USE PullIntoDescriptor*
ReadableByteStreamControllerShiftPendingPullInto(JSContext* cx, HandleNativeObject controller);

// Streams spec 3.12.16. ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue ( controller )
static MOZ_MUST_USE bool
ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(JSContext* cx,
                                                                 Handle<ReadableByteStreamController*> controller)
{
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 1: Assert: controller.[[closeRequested]] is false.
    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_CloseRequested));

    // Step 2: Repeat the following steps while controller.[[pendingPullIntos]]
    //         is not empty,
    RootedValue val(cx, controller->getFixedSlot(ByteControllerSlot_PendingPullIntos));
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
    Rooted<PullIntoDescriptor*> pullIntoDescriptor(cx);
    while (pendingPullIntos->getDenseInitializedLength() != 0) {
        // Step a: If controller.[[queueTotalSize]] is 0, return.
        double queueTotalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
        if (queueTotalSize == 0)
            return true;

        // Step b: Let pullIntoDescriptor be the first element of
        //         controller.[[pendingPullIntos]].
        pullIntoDescriptor = PeekList<PullIntoDescriptor>(pendingPullIntos);

        // Step c: If ! ReadableByteStreamControllerFillPullIntoDescriptorFromQueue(controller, pullIntoDescriptor)
        //         is true,
        bool ready;
        if (!ReadableByteStreamControllerFillPullIntoDescriptorFromQueue(cx, controller,
                                                                         pullIntoDescriptor,
                                                                         &ready))
        {
            return false;
        }
        if (ready) {
            // Step i: Perform ! ReadableByteStreamControllerShiftPendingPullInto(controller).
            if (!ReadableByteStreamControllerShiftPendingPullInto(cx, controller))
                return false;

            // Step ii: Perform ! ReadableByteStreamControllerCommitPullIntoDescriptor(controller.[[controlledReadableStream]],
            //                                                                         pullIntoDescriptor).
            if (!ReadableByteStreamControllerCommitPullIntoDescriptor(cx, stream,
                                                                      pullIntoDescriptor))
            {
                return false;
            }
        }
    }

    return true;
}

// Streams spec, 3.12.17. ReadableByteStreamControllerPullInto ( controller, view )
static MOZ_MUST_USE JSObject*
ReadableByteStreamControllerPullInto(JSContext* cx,
                                     Handle<ReadableByteStreamController*> controller,
                                     Handle<ArrayBufferViewObject*> view)
{
    MOZ_ASSERT(controller->is<ReadableByteStreamController>());

    // Step 1: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 2: Let elementSize be 1.
    uint32_t elementSize = 1;

    RootedObject ctor(cx);
    // Step 4: If view has a [[TypedArrayName]] internal slot (i.e., it is not a
    //         DataView),
    if (view->is<TypedArrayObject>()) {
        JSProtoKey protoKey = StandardProtoKeyOrNull(view);
        MOZ_ASSERT(protoKey);

        if (!GetBuiltinConstructor(cx, protoKey, &ctor))
            return nullptr;
        elementSize = 1 << TypedArrayShift(view->as<TypedArrayObject>().type());
    } else {
        // Step 3: Let ctor be %DataView% (reordered).
        if (!GetBuiltinConstructor(cx, JSProto_DataView, &ctor))
            return nullptr;
    }

    // Step 5: Let pullIntoDescriptor be Record {[[buffer]]: view.[[ViewedArrayBuffer]],
    //                                           [[byteOffset]]: view.[[ByteOffset]],
    //                                           [[byteLength]]: view.[[ByteLength]],
    //                                           [[bytesFilled]]: 0,
    //                                           [[elementSize]]: elementSize,
    //                                           [[ctor]]: ctor,
    //                                           [[readerType]]: "byob"}.
    bool dummy;
    RootedArrayBufferObject buffer(cx, &JS_GetArrayBufferViewBuffer(cx, view, &dummy)
                                       ->as<ArrayBufferObject>());
    if (!buffer)
        return nullptr;

    uint32_t byteOffset = JS_GetArrayBufferViewByteOffset(view);
    uint32_t byteLength = JS_GetArrayBufferViewByteLength(view);
    Rooted<PullIntoDescriptor*> pullIntoDescriptor(cx);
    pullIntoDescriptor = PullIntoDescriptor::create(cx, buffer, byteOffset, byteLength, 0,
                                                    elementSize, ctor,
                                                    ReaderType_BYOB);
    if (!pullIntoDescriptor)
        return nullptr;

    // Step 6: If controller.[[pendingPullIntos]] is not empty,
    RootedValue val(cx, controller->getFixedSlot(ByteControllerSlot_PendingPullIntos));
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
    if (pendingPullIntos->getDenseInitializedLength() != 0) {
        // Step a: Set pullIntoDescriptor.[[buffer]] to
        //         ! TransferArrayBuffer(pullIntoDescriptor.[[buffer]]).
        RootedArrayBufferObject transferredBuffer(cx, TransferArrayBuffer(cx, buffer));
        if (!transferredBuffer)
            return nullptr;
        pullIntoDescriptor->setBuffer(transferredBuffer);

        // Step b: Append pullIntoDescriptor as the last element of
        //         controller.[[pendingPullIntos]].
        val = ObjectValue(*pullIntoDescriptor);
        if (!AppendToList(cx, pendingPullIntos, val))
            return nullptr;

        // Step c: Return ! ReadableStreamAddReadIntoRequest(stream).
        return ReadableStreamAddReadIntoRequest(cx, stream);
    }

    // Step 7: If stream.[[state]] is "closed",
    if (stream->closed()) {
        // Step a: Let emptyView be ! Construct(ctor, pullIntoDescriptor.[[buffer]],
        //                                            pullIntoDescriptor.[[byteOffset]], 0).
        FixedConstructArgs<3> args(cx);
        args[0].setObject(*buffer);
        args[1].setInt32(byteOffset);
        args[2].setInt32(0);
        RootedObject emptyView(cx, JS_New(cx, ctor, args));
        if (!emptyView)
            return nullptr;

        // Step b: Return a promise resolved with
        //         ! CreateIterResultObject(emptyView, true).
        RootedValue val(cx, ObjectValue(*emptyView));
        RootedObject iterResult(cx, CreateIterResultObject(cx, val, true));
        if (!iterResult)
            return nullptr;
        val = ObjectValue(*iterResult);
        return PromiseObject::unforgeableResolve(cx, val);
    }

    // Step 8: If controller.[[queueTotalSize]] > 0,
    double queueTotalSize = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    if (queueTotalSize > 0) {
        // Step a: If ! ReadableByteStreamControllerFillPullIntoDescriptorFromQueue(controller,
        //                                                                          pullIntoDescriptor)
        //         is true,
        bool ready;
        if (!ReadableByteStreamControllerFillPullIntoDescriptorFromQueue(cx, controller,
                                                                         pullIntoDescriptor, &ready))
        {
            return nullptr;
        }

        if (ready) {
            // Step i: Let filledView be
            //         ! ReadableByteStreamControllerConvertPullIntoDescriptor(pullIntoDescriptor).
            RootedObject filledView(cx);
            filledView = ReadableByteStreamControllerConvertPullIntoDescriptor(cx,
                                                                               pullIntoDescriptor);
            if (!filledView)
                return nullptr;

            // Step ii: Perform ! ReadableByteStreamControllerHandleQueueDrain(controller).
            if (!ReadableByteStreamControllerHandleQueueDrain(cx, controller))
                return nullptr;

            // Step iii: Return a promise resolved with
            //           ! CreateIterResultObject(filledView, false).
            val = ObjectValue(*filledView);
            RootedObject iterResult(cx, CreateIterResultObject(cx, val, false));
            if (!iterResult)
                return nullptr;
            val = ObjectValue(*iterResult);
            return PromiseObject::unforgeableResolve(cx, val);
        }

        // Step b: If controller.[[closeRequested]] is true,
        if (ControllerFlags(controller) & ControllerFlag_CloseRequested) {
            // Step i: Let e be a TypeError exception.
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_READABLESTREAMCONTROLLER_CLOSED, "read");

            // Not much we can do about uncatchable exceptions, just bail.
            RootedValue e(cx);
            if (!GetAndClearException(cx, &e))
                return nullptr;

            // Step ii: Perform ! ReadableByteStreamControllerError(controller, e).
            if (!ReadableStreamControllerError(cx, controller, e))
                return nullptr;

            // Step iii: Return a promise rejected with e.
            return PromiseObject::unforgeableReject(cx, e);
        }
    }

    // Step 9: Set pullIntoDescriptor.[[buffer]] to
    //         ! TransferArrayBuffer(pullIntoDescriptor.[[buffer]]).
    RootedArrayBufferObject transferredBuffer(cx, TransferArrayBuffer(cx, buffer));
    if (!transferredBuffer)
        return nullptr;
    pullIntoDescriptor->setBuffer(transferredBuffer);

    // Step 10: Append pullIntoDescriptor as the last element of
    //          controller.[[pendingPullIntos]].
    val = ObjectValue(*pullIntoDescriptor);
    if (!AppendToList(cx, pendingPullIntos, val))
        return nullptr;

    // Step 11: Let promise be ! ReadableStreamAddReadIntoRequest(stream).
    Rooted<PromiseObject*> promise(cx, ReadableStreamAddReadIntoRequest(cx, stream));
    if (!promise)
        return nullptr;

    // Step 12: Perform ! ReadableByteStreamControllerCallPullIfNeeded(controller).
    if (!ReadableStreamControllerCallPullIfNeeded(cx, controller))
        return nullptr;

    // Step 13: Return promise.
    return promise;
}

static MOZ_MUST_USE bool
ReadableByteStreamControllerRespondInternal(JSContext* cx,
                                            Handle<ReadableByteStreamController*> controller,
                                            double bytesWritten);

// Streams spec 3.12.18. ReadableByteStreamControllerRespond( controller, bytesWritten )
static MOZ_MUST_USE bool
ReadableByteStreamControllerRespond(JSContext* cx,
                                    Handle<ReadableByteStreamController*> controller,
                                    HandleValue bytesWrittenVal)
{
    MOZ_ASSERT(controller->is<ReadableByteStreamController>());

    // Step 1: Let bytesWritten be ? ToNumber(bytesWritten).
    double bytesWritten;
    if (!ToNumber(cx, bytesWrittenVal, &bytesWritten))
        return false;

    // Step 2: If ! IsFiniteNonNegativeNumber(bytesWritten) is false,
    if (bytesWritten < 0 || mozilla::IsNaN(bytesWritten) || mozilla::IsInfinite(bytesWritten)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_NUMBER_MUST_BE_FINITE_NON_NEGATIVE, "bytesWritten");
        return false;
    }

    // Step 3: Assert: controller.[[pendingPullIntos]] is not empty.
#if DEBUG
    Value val = controller->getFixedSlot(ByteControllerSlot_PendingPullIntos);
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
    MOZ_ASSERT(pendingPullIntos->getDenseInitializedLength() != 0);
#endif // DEBUG

    // Step 4: Perform ? ReadableByteStreamControllerRespondInternal(controller, bytesWritten).
    return ReadableByteStreamControllerRespondInternal(cx, controller, bytesWritten);
}

// Streams spec 3.12.19. ReadableByteStreamControllerRespondInClosedState( controller, firstDescriptor )
static MOZ_MUST_USE bool
ReadableByteStreamControllerRespondInClosedState(JSContext* cx,
                                                   Handle<ReadableByteStreamController*> controller,
                                                   Handle<PullIntoDescriptor*> firstDescriptor)
{
    // Step 1: Set firstDescriptor.[[buffer]] to
    //         ! TransferArrayBuffer(firstDescriptor.[[buffer]]).
    RootedArrayBufferObject buffer(cx, firstDescriptor->buffer());
    RootedArrayBufferObject transferredBuffer(cx, TransferArrayBuffer(cx, buffer));
    if (!transferredBuffer)
        return false;
    firstDescriptor->setBuffer(transferredBuffer);

    // Step 2: Assert: firstDescriptor.[[bytesFilled]] is 0.
    MOZ_ASSERT(firstDescriptor->bytesFilled() == 0);

    // Step 3: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 4: If ReadableStreamHasBYOBReader(stream) is true,
    if (ReadableStreamHasBYOBReader(stream)) {
        // Step a: Repeat the following steps while
        //         ! ReadableStreamGetNumReadIntoRequests(stream) > 0,
        Rooted<PullIntoDescriptor*> descriptor(cx);
        while (ReadableStreamGetNumReadRequests(stream) > 0) {
            // Step i: Let pullIntoDescriptor be
            //         ! ReadableByteStreamControllerShiftPendingPullInto(controller).
            descriptor = ReadableByteStreamControllerShiftPendingPullInto(cx, controller);
            if (!descriptor)
                return false;

            // Step ii: Perform !
            //          ReadableByteStreamControllerCommitPullIntoDescriptor(stream,
            //                                                               pullIntoDescriptor).
            if (!ReadableByteStreamControllerCommitPullIntoDescriptor(cx, stream, descriptor))
                return false;
        }
    }

    return true;
}

// Streams spec 3.12.20.
// ReadableByteStreamControllerRespondInReadableState( controller, bytesWritten, pullIntoDescriptor )
static MOZ_MUST_USE bool
ReadableByteStreamControllerRespondInReadableState(JSContext* cx,
                                                   Handle<ReadableByteStreamController*> controller,
                                                   uint32_t bytesWritten,
                                                   Handle<PullIntoDescriptor*> pullIntoDescriptor)
{
    // Step 1: If pullIntoDescriptor.[[bytesFilled]] + bytesWritten > pullIntoDescriptor.[[byteLength]],
    //         throw a RangeError exception.
    uint32_t bytesFilled = pullIntoDescriptor->bytesFilled();
    uint32_t byteLength = pullIntoDescriptor->byteLength();
    if (bytesFilled + bytesWritten > byteLength) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLEBYTESTREAMCONTROLLER_INVALID_BYTESWRITTEN);
        return false;
    }

    // Step 2: Perform ! ReadableByteStreamControllerFillHeadPullIntoDescriptor(controller,
    //                                                                          bytesWritten,
    //                                                                          pullIntoDescriptor).
    ReadableByteStreamControllerFillHeadPullIntoDescriptor(controller, bytesWritten,
                                                           pullIntoDescriptor);
    bytesFilled += bytesWritten;

    // Step 3: If pullIntoDescriptor.[[bytesFilled]] <
    //         pullIntoDescriptor.[[elementSize]], return.
    uint32_t elementSize = pullIntoDescriptor->elementSize();
    if (bytesFilled < elementSize)
        return true;

    // Step 4: Perform ! ReadableByteStreamControllerShiftPendingPullInto(controller).
    if (!ReadableByteStreamControllerShiftPendingPullInto(cx, controller))
        return false;

    // Step 5: Let remainderSize be pullIntoDescriptor.[[bytesFilled]] mod
    //         pullIntoDescriptor.[[elementSize]].
    uint32_t remainderSize = bytesFilled % elementSize;

    // Step 6: If remainderSize > 0,
    RootedArrayBufferObject buffer(cx, pullIntoDescriptor->buffer());
    if (remainderSize > 0) {
        // Step a: Let end be pullIntoDescriptor.[[byteOffset]] +
        //         pullIntoDescriptor.[[bytesFilled]].
        uint32_t end = pullIntoDescriptor->byteOffset() + bytesFilled;

        // Step b: Let remainder be ? CloneArrayBuffer(pullIntoDescriptor.[[buffer]],
        //                                             end − remainderSize,
        //                                             remainderSize, %ArrayBuffer%).
        // TODO: this really, really should just use a slot to store the remainder.
        RootedObject remainderObj(cx, JS_NewArrayBuffer(cx, remainderSize));
        if (!remainderObj)
            return false;
        RootedArrayBufferObject remainder(cx, &remainderObj->as<ArrayBufferObject>());
        ArrayBufferObject::copyData(remainder, 0, buffer, end - remainderSize, remainderSize);

        // Step c: Perform ! ReadableByteStreamControllerEnqueueChunkToQueue(controller,
        //                                                                   remainder, 0,
        //                                                                   remainder.[[ByteLength]]).
        // Note: `remainderSize` is equivalent to remainder.[[ByteLength]].
        if (!ReadableByteStreamControllerEnqueueChunkToQueue(cx, controller, remainder, 0,
                                                             remainderSize))
        {
            return false;
        }
    }

    // Step 7: Set pullIntoDescriptor.[[buffer]] to
    //         ! TransferArrayBuffer(pullIntoDescriptor.[[buffer]]).
    RootedArrayBufferObject transferredBuffer(cx, TransferArrayBuffer(cx, buffer));
    if (!transferredBuffer)
        return false;
    pullIntoDescriptor->setBuffer(transferredBuffer);

    // Step 8: Set pullIntoDescriptor.[[bytesFilled]] to pullIntoDescriptor.[[bytesFilled]] −
    //         remainderSize.
    pullIntoDescriptor->setBytesFilled(bytesFilled - remainderSize);

    // Step 9: Perform ! ReadableByteStreamControllerCommitPullIntoDescriptor(controller.[[controlledReadableStream]],
    //                                                                        pullIntoDescriptor).
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));
    if (!ReadableByteStreamControllerCommitPullIntoDescriptor(cx, stream, pullIntoDescriptor))
        return false;

    // Step 10: Perform ! ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(controller).
    return ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(cx, controller);
}

// Streams spec, 3.12.21. ReadableByteStreamControllerRespondInternal ( controller, bytesWritten )
static MOZ_MUST_USE bool
ReadableByteStreamControllerRespondInternal(JSContext* cx,
                                            Handle<ReadableByteStreamController*> controller,
                                            double bytesWritten)
{
    // Step 1: Let firstDescriptor be the first element of controller.[[pendingPullIntos]].
    RootedValue val(cx, controller->getFixedSlot(ByteControllerSlot_PendingPullIntos));
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
    Rooted<PullIntoDescriptor*> firstDescriptor(cx);
    firstDescriptor = PeekList<PullIntoDescriptor>(pendingPullIntos);

    // Step 2: Let stream be controller.[[controlledReadableStream]].
    Rooted<ReadableStream*> stream(cx, StreamFromController(controller));

    // Step 3: If stream.[[state]] is "closed",
    if (stream->closed()) {
        // Step a: If bytesWritten is not 0, throw a TypeError exception.
        if (bytesWritten != 0) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_READABLESTREAMBYOBREQUEST_RESPOND_CLOSED);
            return false;
        }

        // Step b: Perform
        //         ! ReadableByteStreamControllerRespondInClosedState(controller, firstDescriptor).
        return ReadableByteStreamControllerRespondInClosedState(cx, controller, firstDescriptor);
    }

    // Step 4: Otherwise,
    // Step a: Assert: stream.[[state]] is "readable".
    MOZ_ASSERT(stream->readable());

    // Step b: Perform ? ReadableByteStreamControllerRespondInReadableState(controller,
    //                                                                      bytesWritten,
    //                                                                      firstDescriptor).
    return ReadableByteStreamControllerRespondInReadableState(cx, controller, bytesWritten,
                                                              firstDescriptor);
}

// Streams spec, 3.12.22. ReadableByteStreamControllerRespondWithNewView ( controller, view )
static MOZ_MUST_USE bool
ReadableByteStreamControllerRespondWithNewView(JSContext* cx,
                                               Handle<ReadableByteStreamController*> controller,
                                               HandleObject view)
{
    // Step 1: Assert: controller.[[pendingPullIntos]] is not empty.
    RootedValue val(cx, controller->getFixedSlot(ByteControllerSlot_PendingPullIntos));
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
    MOZ_ASSERT(pendingPullIntos->getDenseInitializedLength() != 0);

    // Step 2: Let firstDescriptor be the first element of controller.[[pendingPullIntos]].
    Rooted<PullIntoDescriptor*> firstDescriptor(cx);
    firstDescriptor = PeekList<PullIntoDescriptor>(pendingPullIntos);

    // Step 3: If firstDescriptor.[[byteOffset]] + firstDescriptor.[[bytesFilled]]
    //         is not view.[[ByteOffset]], throw a RangeError exception.
    uint32_t byteOffset = uint32_t(JS_GetArrayBufferViewByteOffset(view));
    if (firstDescriptor->byteOffset() + firstDescriptor->bytesFilled() != byteOffset) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLEBYTESTREAMCONTROLLER_INVALID_VIEW_OFFSET);
        return false;
    }

    // Step 4: If firstDescriptor.[[byteLength]] is not view.[[ByteLength]],
    //         throw a RangeError exception.
    uint32_t byteLength = JS_GetArrayBufferViewByteLength(view);
    if (firstDescriptor->byteLength() != byteLength) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLEBYTESTREAMCONTROLLER_INVALID_VIEW_SIZE);
        return false;
    }

    // Step 5: Set firstDescriptor.[[buffer]] to view.[[ViewedArrayBuffer]].
    bool dummy;
    RootedArrayBufferObject buffer(cx,
                                   &AsArrayBuffer(JS_GetArrayBufferViewBuffer(cx, view, &dummy)));
    if (!buffer)
        return false;
    firstDescriptor->setBuffer(buffer);

    // Step 6: Perform ? ReadableByteStreamControllerRespondInternal(controller,
    //                                                               view.[[ByteLength]]).
    return ReadableByteStreamControllerRespondInternal(cx, controller, byteLength);
}

// Streams spec, 3.12.23. ReadableByteStreamControllerShiftPendingPullInto ( controller )
static MOZ_MUST_USE PullIntoDescriptor*
ReadableByteStreamControllerShiftPendingPullInto(JSContext* cx, HandleNativeObject controller)
{
    MOZ_ASSERT(controller->is<ReadableByteStreamController>());

    // Step 1: Let descriptor be the first element of controller.[[pendingPullIntos]].
    // Step 2: Remove descriptor from controller.[[pendingPullIntos]], shifting
    //         all other elements downward (so that the second becomes the first,
    //         and so on).
    RootedValue val(cx, controller->getFixedSlot(ByteControllerSlot_PendingPullIntos));
    RootedNativeObject pendingPullIntos(cx, &val.toObject().as<NativeObject>());
    Rooted<PullIntoDescriptor*> descriptor(cx);
    descriptor = ShiftFromList<PullIntoDescriptor>(cx, pendingPullIntos);
    MOZ_ASSERT(descriptor);

    // Step 3: Perform ! ReadableByteStreamControllerInvalidateBYOBRequest(controller).
    ReadableByteStreamControllerInvalidateBYOBRequest(controller);

    // Step 4: Return descriptor.
    return descriptor;
}

// Streams spec, 3.12.24. ReadableByteStreamControllerShouldCallPull ( controller )
// Unified with 3.9.3 above.

// Streams spec, 6.1.2. new ByteLengthQueuingStrategy({ highWaterMark })
bool
js::ByteLengthQueuingStrategy::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    RootedObject strategy(cx, NewBuiltinClassInstance<ByteLengthQueuingStrategy>(cx));
    if (!strategy)
        return false;

    RootedObject argObj(cx, ToObject(cx, args.get(0)));
    if (!argObj)
      return false;

    RootedValue highWaterMark(cx);
    if (!GetProperty(cx, argObj, argObj, cx->names().highWaterMark, &highWaterMark))
      return false;

    if (!SetProperty(cx, strategy, cx->names().highWaterMark, highWaterMark))
      return false;

    args.rval().setObject(*strategy);
    return true;
}

// Streams spec 6.1.3.1. size ( chunk )
bool
ByteLengthQueuingStrategy_size(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: Return ? GetV(chunk, "byteLength").
    return GetProperty(cx, args.get(0), cx->names().byteLength, args.rval());
}

static const JSPropertySpec ByteLengthQueuingStrategy_properties[] = {
    JS_PS_END
};

static const JSFunctionSpec ByteLengthQueuingStrategy_methods[] = {
    JS_FN("size", ByteLengthQueuingStrategy_size, 1, 0),
    JS_FS_END
};

CLASS_SPEC(ByteLengthQueuingStrategy, 1, 0, 0, 0, JS_NULL_CLASS_OPS);

// Streams spec, 6.2.2. new CountQueuingStrategy({ highWaterMark })
bool
js::CountQueuingStrategy::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    Rooted<CountQueuingStrategy*> strategy(cx, NewBuiltinClassInstance<CountQueuingStrategy>(cx));
    if (!strategy)
        return false;

    RootedObject argObj(cx, ToObject(cx, args.get(0)));
    if (!argObj)
      return false;

    RootedValue highWaterMark(cx);
    if (!GetProperty(cx, argObj, argObj, cx->names().highWaterMark, &highWaterMark))
      return false;

    if (!SetProperty(cx, strategy, cx->names().highWaterMark, highWaterMark))
      return false;

    args.rval().setObject(*strategy);
    return true;
}

// Streams spec 6.2.3.1. size ( chunk )
bool
CountQueuingStrategy_size(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1: Return 1.
    args.rval().setInt32(1);
    return true;
}

static const JSPropertySpec CountQueuingStrategy_properties[] = {
    JS_PS_END
};

static const JSFunctionSpec CountQueuingStrategy_methods[] = {
    JS_FN("size", CountQueuingStrategy_size, 0, 0),
    JS_FS_END
};

CLASS_SPEC(CountQueuingStrategy, 1, 0, 0, 0, JS_NULL_CLASS_OPS);

#undef CLASS_SPEC

// Streams spec, 6.3.1. DequeueValue ( container ) nothrow
inline static MOZ_MUST_USE bool
DequeueValue(JSContext* cx, HandleNativeObject container, MutableHandleValue chunk)
{
    // Step 1: Assert: container has [[queue]] and [[queueTotalSize]] internal
    //         slots.
    MOZ_ASSERT(IsQueueContainer(container));

    // Step 2: Assert: queue is not empty.
    RootedValue val(cx, container->getFixedSlot(QueueContainerSlot_Queue));
    RootedNativeObject queue(cx, &val.toObject().as<NativeObject>());
    MOZ_ASSERT(queue->getDenseInitializedLength() > 0);

    // Step 3. Let pair be the first element of queue.
    // Step 4. Remove pair from queue, shifting all other elements downward
    //         (so that the second becomes the first, and so on).
    Rooted<QueueEntry*> pair(cx, ShiftFromList<QueueEntry>(cx, queue));
    MOZ_ASSERT(pair);

    // Step 5: Set container.[[queueTotalSize]] to
    //         container.[[queueTotalSize]] − pair.[[size]].
    // Step 6: If container.[[queueTotalSize]] < 0, set
    //         container.[[queueTotalSize]] to 0.
    //         (This can occur due to rounding errors.)
    double totalSize = container->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();

    totalSize -= pair->size();
    if (totalSize < 0)
        totalSize = 0;
    container->setFixedSlot(QueueContainerSlot_TotalSize, NumberValue(totalSize));

    // Step 7: Return pair.[[value]].
    chunk.set(pair->value());
    return true;
}

// Streams spec, 6.3.2. EnqueueValueWithSize ( container, value, size ) throws
static MOZ_MUST_USE bool
EnqueueValueWithSize(JSContext* cx, HandleNativeObject container, HandleValue value,
                     HandleValue sizeVal)
{
    // Step 1: Assert: container has [[queue]] and [[queueTotalSize]] internal
    //         slots.
    MOZ_ASSERT(IsQueueContainer(container));

    // Step 2: Let size be ? ToNumber(size).
    double size;
    if (!ToNumber(cx, sizeVal, &size))
        return false;

    // Step 3: If ! IsFiniteNonNegativeNumber(size) is false, throw a RangeError
    //         exception.
    if (size < 0 || mozilla::IsNaN(size) || mozilla::IsInfinite(size)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_NUMBER_MUST_BE_FINITE_NON_NEGATIVE, "size");
        return false;
    }

    // Step 4: Append Record {[[value]]: value, [[size]]: size} as the last element
    //         of container.[[queue]].
    RootedValue val(cx, container->getFixedSlot(QueueContainerSlot_Queue));
    RootedNativeObject queue(cx, &val.toObject().as<NativeObject>());

    QueueEntry* entry = QueueEntry::create(cx, value, size);
    if (!entry)
        return false;
    val = ObjectValue(*entry);
    if (!AppendToList(cx, queue, val))
        return false;

    // Step 5: Set container.[[queueTotalSize]] to
    //         container.[[queueTotalSize]] + size.
    double totalSize = container->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
    container->setFixedSlot(QueueContainerSlot_TotalSize, NumberValue(totalSize + size));

    return true;
}

// Streams spec, 6.3.3. PeekQueueValue ( container ) nothrow
// Used by WritableStream.
// static MOZ_MUST_USE Value
// PeekQueueValue(NativeObject* container)
// {
//     // Step 1: Assert: container has [[queue]] and [[queueTotalSize]] internal
//     //         slots.
//     MOZ_ASSERT(IsReadableStreamController(container));

//     // Step 2: Assert: queue is not empty.
//     Value val = container->getFixedSlot(QueueContainerSlot_Queue);
//     NativeObject* queue = &val.toObject().as<NativeObject>();
//     MOZ_ASSERT(queue->getDenseInitializedLength() > 0);

//     // Step 3: Let pair be the first element of container.[[queue]].
//     QueueEntry* pair = PeekList<QueueEntry>(queue);

//     // Step 4: Return pair.[[value]].
//     return pair->value();
// }

/**
 * Streams spec, 6.3.4. ResetQueue ( container ) nothrow
 */
inline static MOZ_MUST_USE bool
ResetQueue(JSContext* cx, HandleNativeObject container)
{
    // Step 1: Assert: container has [[queue]] and [[queueTotalSize]] internal
    //         slots.
    MOZ_ASSERT(IsQueueContainer(container));

    // Step 2: Set container.[[queue]] to a new empty List.
    if (!SetNewList(cx, container, QueueContainerSlot_Queue))
        return false;

    // Step 3: Set container.[[queueTotalSize]] to 0.
    container->setFixedSlot(QueueContainerSlot_TotalSize, NumberValue(0));

    return true;
}


/**
 * Streams spec, 6.4.1. InvokeOrNoop ( O, P, args )
 */
inline static MOZ_MUST_USE bool
InvokeOrNoop(JSContext* cx, HandleValue O, HandlePropertyName P, HandleValue arg,
             MutableHandleValue rval)
{
    // Step 1: Assert: P is a valid property key (omitted).
    // Step 2: If args was not passed, let args be a new empty List (omitted).
    // Step 3: Let method be ? GetV(O, P).
    RootedValue method(cx);
    if (!GetProperty(cx, O, P, &method))
        return false;

    // Step 4: If method is undefined, return.
    if (method.isUndefined())
        return true;

    // Step 5: Return ? Call(method, O, args).
    return Call(cx, method, O, arg, rval);
}

/**
 * Streams spec, 6.4.3. PromiseInvokeOrNoop ( O, P, args )
 * Specialized to one arg, because that's what all stream related callers use.
 */
static MOZ_MUST_USE JSObject*
PromiseInvokeOrNoop(JSContext* cx, HandleValue O, HandlePropertyName P, HandleValue arg)
{
    if (O.isUndefined() || O.isNull())
        return PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);

    // Step 1: Assert: ! IsPropertyKey(P) is true (implicit).
    // Step 2: Assert: args is a List (omitted).

    // Step 3: Let returnValue be InvokeOrNoop(O, P, args).
    // Step 4: If returnValue is an abrupt completion, return a promise
    //         rejected with returnValue.[[Value]].
    RootedValue returnValue(cx);
    if (!InvokeOrNoop(cx, O, P, arg, &returnValue))
        return PromiseRejectedWithPendingError(cx);

    // Step 5: Otherwise, return a promise resolved with returnValue.[[Value]].
    return PromiseObject::unforgeableResolve(cx, returnValue);
}

/**
 * Streams spec, 6.4.4 TransferArrayBuffer ( O )
 */
static MOZ_MUST_USE ArrayBufferObject*
TransferArrayBuffer(JSContext* cx, HandleObject buffer)
{
    // Step 1 (implicit).

    // Step 2.
    MOZ_ASSERT(buffer->is<ArrayBufferObject>());

    // Step 3.
    MOZ_ASSERT(!JS_IsDetachedArrayBufferObject(buffer));

    // Step 5 (reordered).
    uint32_t size = buffer->as<ArrayBufferObject>().byteLength();

    // Steps 4, 6.
    void* contents = JS_StealArrayBufferContents(cx, buffer);
    if (!contents)
        return nullptr;
    MOZ_ASSERT(JS_IsDetachedArrayBufferObject(buffer));

    // Step 7.
    RootedObject transferredBuffer(cx, JS_NewArrayBufferWithContents(cx, size, contents));
    if (!transferredBuffer)
        return nullptr;
    return &transferredBuffer->as<ArrayBufferObject>();
}

// Streams spec, 6.4.5. ValidateAndNormalizeHighWaterMark ( highWaterMark )
static MOZ_MUST_USE bool
ValidateAndNormalizeHighWaterMark(JSContext* cx, HandleValue highWaterMarkVal, double* highWaterMark)
{
    // Step 1: Set highWaterMark to ? ToNumber(highWaterMark).
    if (!ToNumber(cx, highWaterMarkVal, highWaterMark))
        return false;

    // Step 2: If highWaterMark is NaN, throw a TypeError exception.
    // Step 3: If highWaterMark < 0, throw a RangeError exception.
    if (mozilla::IsNaN(*highWaterMark) || *highWaterMark < 0) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_STREAM_INVALID_HIGHWATERMARK);
        return false;
    }

    // Step 4: Return highWaterMark.
    return true;
}

// Streams spec, 6.4.6. ValidateAndNormalizeQueuingStrategy ( size, highWaterMark )
static MOZ_MUST_USE bool
ValidateAndNormalizeQueuingStrategy(JSContext* cx, HandleValue size,
                                    HandleValue highWaterMarkVal, double* highWaterMark)
{
    // Step 1: If size is not undefined and ! IsCallable(size) is false, throw a
    //         TypeError exception.
    if (!size.isUndefined() && !IsCallable(size)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_FUNCTION,
                                  "ReadableStream argument options.size");
        return false;
    }

    // Step 2: Let highWaterMark be ? ValidateAndNormalizeHighWaterMark(highWaterMark).
    if (!ValidateAndNormalizeHighWaterMark(cx, highWaterMarkVal, highWaterMark))
        return false;

    // Step 3: Return Record {[[size]]: size, [[highWaterMark]]: highWaterMark}.
    return true;
}

MOZ_MUST_USE bool
js::ReadableStreamReaderCancel(JSContext* cx, HandleObject readerObj, HandleValue reason)
{
    MOZ_ASSERT(IsReadableStreamReader(readerObj));
    RootedNativeObject reader(cx, &readerObj->as<NativeObject>());
    MOZ_ASSERT(StreamFromReader(reader));
    return ReadableStreamReaderGenericCancel(cx, reader, reason);
}

MOZ_MUST_USE bool
js::ReadableStreamReaderReleaseLock(JSContext* cx, HandleObject readerObj)
{
    MOZ_ASSERT(IsReadableStreamReader(readerObj));
    RootedNativeObject reader(cx, &readerObj->as<NativeObject>());
    MOZ_ASSERT(ReadableStreamGetNumReadRequests(StreamFromReader(reader)) == 0);
    return ReadableStreamReaderGenericRelease(cx, reader);
}

MOZ_MUST_USE bool
ReadableStream::enqueue(JSContext* cx, Handle<ReadableStream*> stream, HandleValue chunk)
{
    Rooted<ReadableStreamDefaultController*> controller(cx);
    controller = &ControllerFromStream(stream)->as<ReadableStreamDefaultController>();

    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_CloseRequested));
    MOZ_ASSERT(stream->readable());

    return ReadableStreamDefaultControllerEnqueue(cx, controller, chunk);
}

MOZ_MUST_USE bool
ReadableStream::enqueueBuffer(JSContext* cx, Handle<ReadableStream*> stream,
                              Handle<ArrayBufferObject*> chunk)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &ControllerFromStream(stream)->as<ReadableByteStreamController>();

    MOZ_ASSERT(!(ControllerFlags(controller) & ControllerFlag_CloseRequested));
    MOZ_ASSERT(stream->readable());

    return ReadableByteStreamControllerEnqueue(cx, controller, chunk);
}

void
ReadableStream::desiredSize(bool* hasSize, double* size) const
{
    if (errored()) {
        *hasSize = false;
        return;
    }

    *hasSize = true;

    if (closed()) {
        *size = 0;
        return;
    }

    NativeObject* controller = ControllerFromStream(this);
    *size = ReadableStreamControllerGetDesiredSizeUnchecked(controller);
}

/*static */ bool
ReadableStream::getExternalSource(JSContext* cx, Handle<ReadableStream*> stream, void** source)
{
    MOZ_ASSERT(stream->mode() == JS::ReadableStreamMode::ExternalSource);
    if (stream->locked()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_READABLESTREAM_LOCKED);
        return false;
    }
    if (!stream->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE,
                                  "ReadableStreamGetExternalUnderlyingSource");
        return false;
    }

    auto controller = &ControllerFromStream(stream)->as<ReadableByteStreamController>();
    AddControllerFlags(controller, ControllerFlag_SourceLocked);
    *source = controller->getFixedSlot(ControllerSlot_UnderlyingSource).toPrivate();
    return true;
}

void
ReadableStream::releaseExternalSource()
{
    MOZ_ASSERT(mode() == JS::ReadableStreamMode::ExternalSource);
    MOZ_ASSERT(locked());
    auto controller = ControllerFromStream(this);
    MOZ_ASSERT(ControllerFlags(controller) & ControllerFlag_SourceLocked);
    RemoveControllerFlags(controller, ControllerFlag_SourceLocked);
}

uint8_t
ReadableStream::embeddingFlags() const
{
    uint8_t flags = ControllerFlags(ControllerFromStream(this)) >> ControllerEmbeddingFlagsOffset;
    MOZ_ASSERT_IF(flags, mode() == JS::ReadableStreamMode::ExternalSource);
    return flags;
}

// Streams spec, 3.10.4.4. steps 1-3
// and
// Streams spec, 3.12.8. steps 8-9
//
// Adapted to handling updates signaled by the embedding for streams with
// external underlying sources.
//
// The remaining steps of those two functions perform checks and asserts that
// don't apply to streams with external underlying sources.
MOZ_MUST_USE bool
ReadableStream::updateDataAvailableFromSource(JSContext* cx, Handle<ReadableStream*> stream,
                                              uint32_t availableData)
{
    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &ControllerFromStream(stream)->as<ReadableByteStreamController>();

    // Step 2: If this.[[closeRequested]] is true, throw a TypeError exception.
    if (ControllerFlags(controller) & ControllerFlag_CloseRequested) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_CLOSED, "enqueue");
        return false;
    }

    // Step 3: If this.[[controlledReadableStream]].[[state]] is not "readable",
    //         throw a TypeError exception.
    if (!StreamFromController(controller)->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE, "enqueue");
        return false;
    }

    RemoveControllerFlags(controller, ControllerFlag_Pulling | ControllerFlag_PullAgain);

#if DEBUG
    double oldAvailableData = controller->getFixedSlot(QueueContainerSlot_TotalSize).toNumber();
#endif // DEBUG
    controller->setFixedSlot(QueueContainerSlot_TotalSize, NumberValue(availableData));

    // Step 8.a: If ! ReadableStreamGetNumReadRequests(stream) is 0,
    // Reordered because for externally-sourced streams it applies regardless
    // of reader type.
    if (ReadableStreamGetNumReadRequests(stream) == 0)
        return true;

    // Step 8: If ! ReadableStreamHasDefaultReader(stream) is true
    if (ReadableStreamHasDefaultReader(stream)) {
        // Step b: Otherwise,
        // Step i: Assert: controller.[[queue]] is empty.
        MOZ_ASSERT(oldAvailableData == 0);

        // Step ii: Let transferredView be
        //          ! Construct(%Uint8Array%, transferredBuffer, byteOffset, byteLength).
        JSObject* viewObj = JS_NewUint8Array(cx, availableData);
        Rooted<ArrayBufferViewObject*> transferredView(cx, &viewObj->as<ArrayBufferViewObject>());
        if (!transferredView)
            return false;

        Value val = controller->getFixedSlot(ControllerSlot_UnderlyingSource);
        void* underlyingSource = val.toPrivate();

        size_t bytesWritten = 0;
        {
            JS::AutoCheckCannotGC noGC(cx);
            bool dummy;
            void* buffer = JS_GetArrayBufferViewData(transferredView, &dummy, noGC);
            auto cb = cx->runtime()->readableStreamWriteIntoReadRequestCallback;
            MOZ_ASSERT(cb);
            // TODO: use bytesWritten to correctly update the request's state.
            cb(cx, stream, underlyingSource, stream->embeddingFlags(), buffer,
               availableData, &bytesWritten);
        }

        if (!stream->readable()) {
            // The callback closed or errored the stream while filling the view.
            // That already rejected or resolved the pending request and cleared
            // the list, so fulfilling again would shift from an empty list.
            return true;
        }

        // Step iii: Perform ! ReadableStreamFulfillReadRequest(stream, transferredView, false).
        RootedValue chunk(cx, ObjectValue(*transferredView));
        if (!ReadableStreamFulfillReadOrReadIntoRequest(cx, stream, chunk, false))
            return false;

        double remaining = double(availableData) - double(bytesWritten);
        if (remaining < 0)
            remaining = 0;
        controller->setFixedSlot(QueueContainerSlot_TotalSize, NumberValue(remaining));
    } else if (ReadableStreamHasBYOBReader(stream)) {
        // Step 9: Otherwise,
        // Step a: If ! ReadableStreamHasBYOBReader(stream) is true,
        // Step i: Perform
        // (Not needed for external underlying sources.)

        // Step ii: Perform ! ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(controller).
        if (!ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(cx, controller))
            return false;
    } else {
        // Step b: Otherwise,
        // Step i: Assert: ! IsReadableStreamLocked(stream) is false.
        MOZ_ASSERT(!stream->locked());

        // Step ii: Perform
        //          ! ReadableByteStreamControllerEnqueueChunkToQueue(controller,
        //                                                            transferredBuffer,
        //                                                            byteOffset,
        //                                                            byteLength).
        // (Not needed for external underlying sources.)
    }

    return true;
}

MOZ_MUST_USE bool
ReadableStream::close(JSContext* cx, Handle<ReadableStream*> stream)
{
    RootedNativeObject controllerObj(cx, ControllerFromStream(stream));
    if (!VerifyControllerStateForClosing(cx, controllerObj))
        return false;

    if (controllerObj->is<ReadableStreamDefaultController>()) {
        Rooted<ReadableStreamDefaultController*> controller(cx);
        controller = &controllerObj->as<ReadableStreamDefaultController>();
        return ReadableStreamDefaultControllerClose(cx, controller);
    }

    Rooted<ReadableByteStreamController*> controller(cx);
    controller = &controllerObj->as<ReadableByteStreamController>();
    return ReadableByteStreamControllerClose(cx, controller);
}

MOZ_MUST_USE bool
ReadableStream::error(JSContext* cx, Handle<ReadableStream*> stream, HandleValue reason)
{
    // Step 3: If stream.[[state]] is not "readable", throw a TypeError exception.
    if (!stream->readable()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_READABLESTREAMCONTROLLER_NOT_READABLE, "error");
        return false;
    }

    // Step 4: Perform ! ReadableStreamDefaultControllerError(this, e).
    RootedNativeObject controller(cx, ControllerFromStream(stream));
    return ReadableStreamControllerError(cx, controller, reason);
}

MOZ_MUST_USE bool
ReadableStream::tee(JSContext* cx, Handle<ReadableStream*> stream, bool cloneForBranch2,
                    MutableHandle<ReadableStream*> branch1Stream,
                    MutableHandle<ReadableStream*> branch2Stream)
{
    return ReadableStreamTee(cx, stream, false, branch1Stream, branch2Stream);
}

MOZ_MUST_USE NativeObject*
ReadableStream::getReader(JSContext* cx, Handle<ReadableStream*> stream,
                          JS::ReadableStreamReaderMode mode)
{
    if (mode == JS::ReadableStreamReaderMode::Default)
        return CreateReadableStreamDefaultReader(cx, stream);
    return CreateReadableStreamBYOBReader(cx, stream);
}

JS_FRIEND_API(JSObject*)
js::UnwrapReadableStream(JSObject* obj)
{
    if (JSObject* unwrapped = CheckedUnwrap(obj))
        return unwrapped->is<ReadableStream>() ? unwrapped : nullptr;
    return nullptr;
}

JS_FRIEND_API(JSObject*)
js::UnwrapWritableStream(JSObject* obj)
{
  obj = CheckedUnwrap(obj);
  if (!obj)
    return nullptr;
  return obj->is<WritableStream>() ? obj : nullptr;
}

#define CLASS_SPEC(cls, nCtorArgs, nSlots, specFlags, classFlags, classOps) \
const ClassSpec cls::classSpec_ = { \
    GenericCreateConstructor<cls::constructor, nCtorArgs, gc::AllocKind::FUNCTION>, \
    GenericCreatePrototype, \
    nullptr, \
    nullptr, \
    cls##_methods, \
    cls##_properties, \
    nullptr, \
    specFlags \
}; \
\
const Class cls::class_ = { \
    #cls, \
    JSCLASS_HAS_RESERVED_SLOTS(nSlots) | \
    JSCLASS_HAS_CACHED_PROTO(JSProto_##cls) | \
    classFlags, \
    classOps, \
    &cls::classSpec_ \
}; \
\
const Class cls::protoClass_ = { \
    "object", \
    JSCLASS_HAS_CACHED_PROTO(JSProto_##cls), \
    JS_NULL_CLASS_OPS, \
    &cls::classSpec_ \
};

namespace js {

// ---------------------------------------------------------------------------
// TransformStream
// ---------------------------------------------------------------------------

TransformStreamDefaultController*
TransformStream::controller()
{
    return &getFixedSlot(Slot_Controller).toObject().as<TransformStreamDefaultController>();
}

bool
TransformStreamDefaultController::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_CONSTRUCTOR,
                              "TransformStreamDefaultController");
    return false;
}

static bool TransformStreamSetBackpressure(JSContext* cx, Handle<TransformStream*> stream,
                                           bool backpressure);
static bool TransformStreamError(JSContext* cx, Handle<TransformStream*> stream,
                                 HandleValue error);

TransformStream*
TransformStream::create(JSContext* cx, HandleObject proto)
{
    Rooted<TransformStream*> stream(cx, NewObjectWithClassProto<TransformStream>(cx, proto));
    if (!stream)
        return nullptr;

    stream->setFixedSlot(Slot_Flags, Int32Value(0));
    stream->setFixedSlot(Slot_Readable, UndefinedValue());
    stream->setFixedSlot(Slot_Writable, UndefinedValue());
    stream->setFixedSlot(Slot_Controller, UndefinedValue());
    stream->setFixedSlot(Slot_StartPromise, UndefinedValue());

    Rooted<PromiseObject*> initialPromise(cx, PromiseObject::createSkippingExecutor(cx));
    if (!initialPromise)
        return nullptr;
    stream->setFixedSlot(Slot_BackpressureChangePromise, ObjectValue(*initialPromise));

    stream->setFlags(Flag_Backpressure);
    return stream;
}

static bool
TransformStreamSetBackpressure(JSContext* cx, Handle<TransformStream*> stream, bool backpressure)
{
    MOZ_ASSERT(stream->backpressure() != backpressure);

    if (stream->hasBackpressureChangePromise()) {
        Rooted<PromiseObject*> change(cx, stream->backpressureChangePromise());
        if (!PromiseObject::resolve(cx, change, UndefinedHandleValue))
            return false;
    }

    Rooted<PromiseObject*> next(cx, PromiseObject::createSkippingExecutor(cx));
    if (!next)
        return false;
    stream->setFixedSlot(TransformStream::Slot_BackpressureChangePromise, ObjectValue(*next));

    if (backpressure)
        stream->setBackpressure();
    else
        stream->clearBackpressure();
    return true;
}

MOZ_MUST_USE static bool
TransformStreamDefaultControllerClearAlgorithms(JSContext* cx,
                                                Handle<TransformStreamDefaultController*> controller)
{
    controller->setFixedSlot(TransformStreamDefaultController::Slot_TransformAlgorithm,
                             UndefinedValue());
    controller->setFixedSlot(TransformStreamDefaultController::Slot_FlushAlgorithm,
                             UndefinedValue());
    controller->setFixedSlot(TransformStreamDefaultController::Slot_SizeAlgorithm,
                             UndefinedValue());
    return true;
}

MOZ_MUST_USE static bool
TransformStreamErrorWritableAndUnblockWrite(JSContext* cx, Handle<TransformStream*> stream,
                                            HandleValue error)
{
    Rooted<TransformStreamDefaultController*> controller(cx, stream->controller());
    if (!TransformStreamDefaultControllerClearAlgorithms(cx, controller))
        return false;

    Rooted<WritableStream*> writable(cx, stream->writable());
    if (writable->writable()) {
        Rooted<WritableStreamDefaultController*> writableController(cx);
        writableController = WritableControllerFromStream(writable);
        if (!WritableStreamDefaultControllerError(cx, writableController, error))
            return false;
    }

    if (stream->backpressure())
        return TransformStreamSetBackpressure(cx, stream, false);
    return true;
}

MOZ_MUST_USE static bool
TransformStreamError(JSContext* cx, Handle<TransformStream*> stream, HandleValue error)
{
    Rooted<ReadableStream*> readable(cx, stream->readable());
    if (readable->readable()) {
        RootedNativeObject readableController(cx, ControllerFromStream(readable));
        if (!ReadableStreamControllerError(cx, readableController, error))
            return false;
    }
    return TransformStreamErrorWritableAndUnblockWrite(cx, stream, error);
}

static bool
TransformStreamControllerTransformRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<TransformStreamDefaultController>(args.callee());
    Rooted<TransformStream*> stream(cx, controller->stream());
    if (!TransformStreamError(cx, stream, args.get(0)))
        return false;
    JS_SetPendingException(cx, args.get(0));
    return false;
}

MOZ_MUST_USE static JSObject*
TransformStreamDefaultControllerPerformTransform(JSContext* cx,
                                                 Handle<TransformStreamDefaultController*> controller,
                                                 HandleValue chunk)
{
    RootedObject transformPromise(cx);
    RootedValue transformAlgorithm(cx, controller->transformAlgorithm());
    if (!transformAlgorithm.isObject()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
        transformPromise = PromiseRejectedWithPendingError(cx);
    } else {
        RootedValue transformerVal(cx, controller->transformer());
        RootedValue controllerVal(cx, ObjectValue(*controller));
        RootedValue rval(cx);
        if (!Call(cx, transformAlgorithm, transformerVal, chunk, controllerVal, &rval))
            transformPromise = PromiseRejectedWithPendingError(cx);
        else
            transformPromise = PromiseObject::unforgeableResolve(cx, rval);
    }
    if (!transformPromise)
        return nullptr;
    RootedObject onRejected(cx, NewHandler(cx, TransformStreamControllerTransformRejectedHandler,
                                          controller));
    if (!onRejected)
        return nullptr;
    return JS::CallOriginalPromiseThen(cx, transformPromise, nullptr, onRejected);
}

MOZ_MUST_USE static JSObject*
TransformStreamDefaultControllerPerformFlush(JSContext* cx,
                                             Handle<TransformStreamDefaultController*> controller)
{
    RootedObject flushPromise(cx);
    RootedValue flushAlgorithm(cx, controller->flushAlgorithm());
    if (!flushAlgorithm.isObject()) {
        flushPromise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
    } else {
        RootedValue transformerVal(cx, controller->transformer());
        RootedValue controllerVal(cx, ObjectValue(*controller));
        RootedValue rval(cx);
        if (!Call(cx, flushAlgorithm, transformerVal, controllerVal, &rval))
            flushPromise = PromiseRejectedWithPendingError(cx);
        else
            flushPromise = PromiseObject::unforgeableResolve(cx, rval);
    }
    if (!flushPromise)
        return nullptr;

    RootedObject onRejected(cx, NewHandler(cx, TransformStreamControllerTransformRejectedHandler,
                                          controller));
    if (!onRejected)
        return nullptr;
    return JS::CallOriginalPromiseThen(cx, flushPromise, nullptr, onRejected);
}


static bool
TransformStreamDefaultControllerEnqueue(JSContext* cx,
                                        Handle<TransformStreamDefaultController*> controller,
                                        HandleValue chunk);

static bool
TransformStreamDefaultTransformAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(
        cx, TargetFromHandler<TransformStreamDefaultController>(args.callee()));
    if (!TransformStreamDefaultControllerEnqueue(cx, controller, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE static bool
TransformStreamDefaultControllerEnqueue(JSContext* cx,
                                        Handle<TransformStreamDefaultController*> controller,
                                        HandleValue chunk)
{
    Rooted<TransformStream*> stream(cx, controller->stream());
    Rooted<ReadableStream*> readable(cx, stream->readable());
    RootedNativeObject readableController(cx, ControllerFromStream(readable));

    if (!ReadableStreamDefaultControllerCanCloseOrEnqueue(readableController)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_ALREADY_CLOSED);
        return false;
    }

    Rooted<ReadableStreamDefaultController*> defaultController(cx);
    defaultController = &readableController->as<ReadableStreamDefaultController>();
    if (!ReadableStreamDefaultControllerEnqueue(cx, defaultController, chunk)) {
        RootedValue exn(cx);
        if (!GetAndClearException(cx, &exn))
            return false;
        if (!TransformStreamErrorWritableAndUnblockWrite(cx, stream, exn))
            return false;
        RootedValue storedError(cx, readable->getFixedSlot(StreamSlot_StoredError));
        JS_SetPendingException(cx, storedError);
        return false;
    }

    bool backpressure = !ReadableStreamControllerShouldCallPull(defaultController);

    if (backpressure != stream->backpressure()) {
        MOZ_ASSERT(backpressure);
        if (!TransformStreamSetBackpressure(cx, stream, true))
            return false;
    }

    return true;
}

MOZ_MUST_USE static bool
TransformStreamDefaultControllerTerminate(JSContext* cx,
                                          Handle<TransformStreamDefaultController*> controller)
{
    Rooted<TransformStream*> stream(cx, controller->stream());
    Rooted<ReadableStream*> readable(cx, stream->readable());
    RootedNativeObject readableController(cx, ControllerFromStream(readable));
    if (ReadableStreamDefaultControllerCanCloseOrEnqueue(readableController)) {
        Rooted<ReadableStreamDefaultController*> defaultController(cx);
        defaultController = &readableController->as<ReadableStreamDefaultController>();
        if (!ReadableStreamDefaultControllerClose(cx, defaultController))
            return false;
    }

    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
    RootedValue error(cx);
    if (!GetAndClearException(cx, &error))
        return false;
    return TransformStreamErrorWritableAndUnblockWrite(cx, stream, error);
}

static bool
TransformStreamSinkWriteBackpressureHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<TransformStreamDefaultController>(args.callee());
    Rooted<TransformStream*> stream(cx, controller->stream());

    Rooted<WritableStream*> writable(cx, stream->writable());
    if (writable->erroring()) {
        RootedValue storedError(cx, writable->getFixedSlot(WritableStreamSlot_StoredError));
        JS_SetPendingException(cx, storedError);
        return false;
    }

    RootedValue chunk(cx, controller->pendingChunk());
    RootedObject transformPromise(cx,
        TransformStreamDefaultControllerPerformTransform(cx, controller, chunk));
    if (!transformPromise)
        return false;
    args.rval().setObject(*transformPromise);
    return true;
}

static bool
TransformStreamSinkWriteStartRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(
        cx, TargetFromHandler<TransformStreamDefaultController>(args.callee()));
    Rooted<TransformStream*> stream(cx, controller->stream());
    Rooted<WritableStream*> writable(cx, stream->writable());

    if (writable->erroring() || writable->errored()) {
        RootedValue storedError(cx, writable->getFixedSlot(StreamSlot_StoredError));
        cx->setPendingException(storedError, nullptr);
        return false;
    }

    cx->setPendingException(args.get(0), nullptr);
    return false;
}

static bool
TransformStreamSinkStartFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(
        cx, TargetFromHandler<TransformStreamDefaultController>(args.callee()));
    Rooted<TransformStream*> stream(cx, controller->stream());
    stream->clearStartPromise();

    Rooted<WritableStream*> writable(cx, stream->writable());
    if (writable->erroring()) {
        RootedValue storedError(cx, writable->getFixedSlot(WritableStreamSlot_StoredError));
        JS_SetPendingException(cx, storedError);
        return false;
    }

    RootedValue chunk(cx, controller->pendingChunk());
    if (stream->backpressure()) {
        RootedObject changePromise(cx, stream->backpressureChangePromise());
        RootedObject onFulfilled(cx,
            NewHandler(cx, TransformStreamSinkWriteBackpressureHandler, controller));
        if (!onFulfilled)
            return false;
        RootedObject result(cx,
            JS::CallOriginalPromiseThen(cx, changePromise, onFulfilled, nullptr));
        if (!result)
            return false;
        args.rval().setObject(*result);
        return true;
    }

    RootedObject transformPromise(cx,
        TransformStreamDefaultControllerPerformTransform(cx, controller, chunk));
    if (!transformPromise)
        return false;
    args.rval().setObject(*transformPromise);
    return true;
}

static bool
TransformStreamDefaultSinkWriteAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStream*> stream(cx, TargetFromHandler<TransformStream>(args.callee()));
    RootedValue chunk(cx, args.get(0));
    Rooted<TransformStreamDefaultController*> controller(cx, stream->controller());

    // Writes must not run before start() has settled.
    if (stream->hasStartPromise() &&
        stream->startPromise()->state() == JS::PromiseState::Pending) {
        controller->setPendingChunk(chunk);
        RootedObject onFulfilled(cx,
            NewHandler(cx, TransformStreamSinkStartFulfilledHandler, controller));
        if (!onFulfilled)
            return false;
        RootedObject startPromise(cx, stream->startPromise());
        if (!startPromise)
            return false;
    RootedObject onRejected(cx,
        NewHandler(cx, TransformStreamSinkWriteStartRejectedHandler, controller));
    if (!onRejected)
        return false;
    RootedObject result(cx,
        JS::CallOriginalPromiseThen(cx, startPromise, onFulfilled, onRejected));
        if (!result)
            return false;
        args.rval().setObject(*result);
        return true;
    }

    if (!stream->backpressure()) {
        RootedObject transformPromise(cx,
            TransformStreamDefaultControllerPerformTransform(cx, controller, chunk));
        if (!transformPromise)
            return false;
        args.rval().setObject(*transformPromise);
        return true;
    }

    controller->setPendingChunk(chunk);

    RootedObject changePromise(cx, stream->backpressureChangePromise());
    if (!changePromise) {
        RootedObject fresh(cx, PromiseObject::createSkippingExecutor(cx));
        if (!fresh)
            return false;
        stream->setFixedSlot(TransformStream::Slot_BackpressureChangePromise,
                             ObjectValue(*fresh));
        changePromise = fresh;
    }

    RootedObject onFulfilled(cx, NewHandler(cx, TransformStreamSinkWriteBackpressureHandler,
                                           controller));
    if (!onFulfilled)
        return false;

    RootedObject result(cx, JS::CallOriginalPromiseThen(cx, changePromise, onFulfilled, nullptr));
    if (!result)
        return false;
    args.rval().setObject(*result);
    return true;
}

static bool
TransformStreamDefaultSinkAbortAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStream*> stream(cx, TargetFromHandler<TransformStream>(args.callee()));
    if (!TransformStreamError(cx, stream, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
TransformStreamFlushRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<TransformStreamDefaultController>(args.callee());
    Rooted<TransformStream*> stream(cx, controller->stream());
    if (!TransformStreamError(cx, stream, args.get(0)))
        return false;
    JS_SetPendingException(cx, args.get(0));
    return false;
}

static bool
TransformStreamFlushFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<TransformStreamDefaultController>(args.callee());
    Rooted<TransformStream*> stream(cx, controller->stream());

    Rooted<ReadableStream*> readable(cx, stream->readable());
    if (readable->errored()) {
        RootedValue storedError(cx, readable->getFixedSlot(StreamSlot_StoredError));
        JS_SetPendingException(cx, storedError);
        return false;
    }

    if (!TransformStreamDefaultControllerTerminate(cx, controller))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
TransformStreamDefaultSinkCloseAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStream*> stream(cx, TargetFromHandler<TransformStream>(args.callee()));
    Rooted<TransformStreamDefaultController*> controller(cx, stream->controller());

    RootedObject flushPromise(cx, TransformStreamDefaultControllerPerformFlush(cx, controller));
    if (!flushPromise)
        return false;

    RootedObject onFulfilled(cx, NewHandler(cx, TransformStreamFlushFulfilledHandler, controller));
    if (!onFulfilled)
        return false;
    RootedObject onRejected(cx, NewHandler(cx, TransformStreamFlushRejectedHandler, controller));
    if (!onRejected)
        return false;
    RootedObject result(cx, JS::CallOriginalPromiseThen(cx, flushPromise, onFulfilled, onRejected));
    if (!result)
        return false;

    args.rval().setObject(*result);
    return true;
}

static bool
TransformStreamDefaultSourcePullAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStream*> stream(cx, TargetFromHandler<TransformStream>(args.callee()));
    MOZ_ASSERT(stream->backpressure());

    RootedObject changePromise(cx, stream->backpressureChangePromise());
    if (!stream->backpressure()) {
        args.rval().setObject(*changePromise);
        return true;
    }
    if (!TransformStreamSetBackpressure(cx, stream, false))
        return false;
    args.rval().setObject(*changePromise);
    return true;
}

static bool
TransformStreamCancelFulfilledHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(
        cx, TargetFromHandler<TransformStreamDefaultController>(args.callee()));
    Rooted<TransformStream*> stream(cx, controller->stream());
    Rooted<PromiseObject*> finishPromise(cx, controller->finishPromise());

    RootedValue reason(cx, controller->pendingChunk());
    if (!TransformStreamErrorWritableAndUnblockWrite(cx, stream, reason))
        return false;
    if (!PromiseObject::resolve(cx, finishPromise, UndefinedHandleValue))
        return false;

    args.rval().setUndefined();
    return true;
}

static bool
TransformStreamCancelRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(
        cx, TargetFromHandler<TransformStreamDefaultController>(args.callee()));
    Rooted<TransformStream*> stream(cx, controller->stream());
    Rooted<PromiseObject*> finishPromise(cx, controller->finishPromise());
    RootedValue r(cx, args.get(0));

    if (!TransformStreamErrorWritableAndUnblockWrite(cx, stream, r))
        return false;
    if (!PromiseObject::reject(cx, finishPromise, r))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
TransformStreamDefaultSourceCancelAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStream*> stream(cx, TargetFromHandler<TransformStream>(args.callee()));
    Rooted<TransformStreamDefaultController*> controller(cx, stream->controller());
    RootedValue reason(cx, args.get(0));

    if (controller->hasFinishPromise()) {
        args.rval().setObject(*controller->finishPromise());
        return true;
    }

    Rooted<PromiseObject*> finishPromise(cx, PromiseObject::createSkippingExecutor(cx));
    if (!finishPromise)
        return false;
    RootedValue finishPromiseVal(cx, ObjectValue(*finishPromise));
    controller->setFinishPromise(finishPromiseVal);
    controller->setPendingChunk(reason);

    RootedValue cancelAlgorithm(cx, controller->cancelAlgorithm());
    RootedObject cancelPromise(cx);
    if (cancelAlgorithm.isObject()) {
        RootedValue transformerVal(cx, controller->transformer());
        RootedValue rval(cx);
        if (!Call(cx, cancelAlgorithm, transformerVal, reason, &rval))
            return false;
        cancelPromise = PromiseObject::unforgeableResolve(cx, rval);
    } else {
        cancelPromise = PromiseObject::unforgeableResolve(cx, UndefinedHandleValue);
    }
    if (!cancelPromise)
        return false;

    if (!TransformStreamDefaultControllerClearAlgorithms(cx, controller))
        return false;

    RootedObject onFulfilled(cx, NewHandler(cx, TransformStreamCancelFulfilledHandler, controller));
    if (!onFulfilled)
        return false;
    RootedObject onRejected(cx, NewHandler(cx, TransformStreamCancelRejectedHandler, controller));
    if (!onRejected)
        return false;
    if (!JS::AddPromiseReactions(cx, cancelPromise, onFulfilled, onRejected))
        return false;

    args.rval().setObject(*finishPromise);
    return true;
}

static bool
TransformStreamNoopAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE static bool
TransformStreamDefineAlgorithm(JSContext* cx, HandleObject holder, HandlePropertyName name,
                               JSNative fn, HandleObject target)
{
    RootedObject handler(cx, NewHandler(cx, fn, target));
    if (!handler)
        return false;
    RootedValue handlerVal(cx, ObjectValue(*handler));
    RootedId id(cx, NameToId(name));
    return JS_DefinePropertyById(cx, holder, id, handlerVal,
                                 JSPROP_READONLY | JSPROP_ENUMERATE);
}

static bool
TransformStreamDefaultController_enqueue_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<TransformStreamDefaultController>();
    if (!TransformStreamDefaultControllerEnqueue(cx, controller, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
TransformStreamDefaultController_enqueue(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<TransformStreamDefaultController>,
                                TransformStreamDefaultController_enqueue_impl>(cx, args);
}

static bool
TransformStreamDefaultController_terminate_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<TransformStreamDefaultController>();
    if (!TransformStreamDefaultControllerTerminate(cx, controller))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
TransformStreamDefaultController_terminate(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<TransformStreamDefaultController>,
                                TransformStreamDefaultController_terminate_impl>(cx, args);
}

static bool
TransformStreamDefaultController_error_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<TransformStreamDefaultController>();
    Rooted<TransformStream*> stream(cx, controller->stream());
    if (!TransformStreamError(cx, stream, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

static bool
TransformStreamDefaultController_error(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<TransformStreamDefaultController>,
                                TransformStreamDefaultController_error_impl>(cx, args);
}

static bool
TransformStreamDefaultController_desiredSize_impl(JSContext* cx, const CallArgs& args)
{
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = &args.thisv().toObject().as<TransformStreamDefaultController>();
    Rooted<TransformStream*> stream(cx, controller->stream());

    if (stream->backpressure()) {
        args.rval().setInt32(0);
        return true;
    }

    Rooted<ReadableStream*> readable(cx, stream->readable());
    RootedNativeObject readableController(cx, ControllerFromStream(readable));
    args.rval().setNumber(ReadableStreamControllerGetDesiredSizeUnchecked(readableController));
    return true;
}

static bool
TransformStreamDefaultController_desiredSize(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CallNonGenericMethod<Is<TransformStreamDefaultController>,
                                TransformStreamDefaultController_desiredSize_impl>(cx, args);
}

static bool
TransformStreamStartRejectedHandler(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = TargetFromHandler<TransformStreamDefaultController>(args.callee());
    Rooted<TransformStream*> stream(cx, controller->stream());
    if (!TransformStreamError(cx, stream, args.get(0)))
        return false;
    args.rval().setUndefined();
    return true;
}

bool
TransformStream::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!ThrowIfNotConstructing(cx, args, "TransformStream"))
        return false;

    RootedValue transformer(cx, args.get(0));
    if (!transformer.isObject()) {
        if (transformer.isUndefined() || transformer.isNull()) {
            RootedObject empty(cx, NewObjectWithNullTaggedProto<PlainObject>(cx));
            if (!empty)
                return false;
            transformer.setObject(*empty);
        } else {
            ReportArgTypeError(cx, "TransformStream", "object", transformer);
            return false;
        }
    }

    RootedValue readableTypeVal(cx);
    if (!GetProperty(cx, transformer, cx->names().readableType, &readableTypeVal))
        return false;
    if (!readableTypeVal.isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_BAD_READABLETYPE);
        return false;
    }
    RootedValue writableTypeVal(cx);
    if (!GetProperty(cx, transformer, cx->names().writableType, &writableTypeVal))
        return false;
    if (!writableTypeVal.isUndefined()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_BAD_WRITABLETYPE);
        return false;
    }

    HandleValue writableStrategyVal = args.get(1);
    HandleValue readableStrategyVal = args.get(2);

    RootedValue writableSize(cx);
    RootedValue writableHWM(cx);
    if (IsDictionaryArg(writableStrategyVal)) {
        if (!GetProperty(cx, writableStrategyVal, cx->names().size, &writableSize))
            return false;
        if (!GetProperty(cx, writableStrategyVal, cx->names().highWaterMark, &writableHWM))
            return false;
    }
    if (writableHWM.isUndefined())
        writableHWM.setInt32(1);

    RootedValue readableSize(cx);
    RootedValue readableHWM(cx);
    if (IsDictionaryArg(readableStrategyVal)) {
        if (!GetProperty(cx, readableStrategyVal, cx->names().size, &readableSize))
            return false;
        if (!GetProperty(cx, readableStrategyVal, cx->names().highWaterMark, &readableHWM))
            return false;
    }
    if (readableHWM.isUndefined())
        readableHWM.setInt32(0);

    RootedObject newTarget(cx, &args.newTarget().toObject());
    RootedObject proto(cx);
    if (!GetPrototypeFromConstructor(cx, newTarget, &proto))
        return false;
    Rooted<TransformStream*> stream(cx, TransformStream::create(cx, proto));
    if (!stream)
        return false;
    args.rval().setObject(*stream);

    RootedObject self(cx, stream);

    RootedObject writableSink(cx, NewObjectWithNullTaggedProto<PlainObject>(cx));
    if (!writableSink)
        return false;
    if (!TransformStreamDefineAlgorithm(cx, writableSink, cx->names().start,
                                        TransformStreamNoopAlgorithm, self))
        return false;
    if (!TransformStreamDefineAlgorithm(cx, writableSink, cx->names().write,
                                        TransformStreamDefaultSinkWriteAlgorithm, self))
        return false;
    if (!TransformStreamDefineAlgorithm(cx, writableSink, cx->names().close,
                                        TransformStreamDefaultSinkCloseAlgorithm, self))
        return false;
    if (!TransformStreamDefineAlgorithm(cx, writableSink, cx->names().abort,
                                        TransformStreamDefaultSinkAbortAlgorithm, self))
        return false;

    RootedValue writableSinkVal(cx, ObjectValue(*writableSink));
    Rooted<WritableStream*> writable(cx, WritableStream::create(cx, writableSinkVal, writableSize,
                                                               writableHWM));
    if (!writable)
        return false;
    stream->setFixedSlot(TransformStream::Slot_Writable, ObjectValue(*writable));

    RootedObject readableSource(cx, NewObjectWithNullTaggedProto<PlainObject>(cx));
    if (!readableSource)
        return false;
    if (!TransformStreamDefineAlgorithm(cx, readableSource, cx->names().start,
                                        TransformStreamNoopAlgorithm, self))
        return false;
    if (!TransformStreamDefineAlgorithm(cx, readableSource, cx->names().pull,
                                        TransformStreamDefaultSourcePullAlgorithm, self))
        return false;
    if (!TransformStreamDefineAlgorithm(cx, readableSource, cx->names().cancel,
                                        TransformStreamDefaultSourceCancelAlgorithm, self))
        return false;

    RootedValue readableSourceVal(cx, ObjectValue(*readableSource));
    Rooted<ReadableStream*> readable(cx, ReadableStream::createDefaultStream(cx, readableSourceVal,
                                                                            readableSize,
                                                                            readableHWM));
    if (!readable)
        return false;
    stream->setFixedSlot(TransformStream::Slot_Readable, ObjectValue(*readable));

    RootedObject controllerProto(cx);
    if (!GetBuiltinPrototype(cx, JSProto_TransformStreamDefaultController, &controllerProto))
        return false;

    Rooted<TransformStreamDefaultController*> controller(cx);
    controller = NewObjectWithClassProto<TransformStreamDefaultController>(cx, controllerProto);
    if (!controller)
        return false;

    controller->setFixedSlot(TransformStreamDefaultController::Slot_FinishPromise,
                             UndefinedValue());
    controller->setFixedSlot(TransformStreamDefaultController::Slot_CancelAlgorithm,
                             UndefinedValue());
    controller->setFixedSlot(TransformStreamDefaultController::Slot_Stream, ObjectValue(*stream));
    controller->setFixedSlot(TransformStreamDefaultController::Slot_Transformer, transformer);
    controller->setFixedSlot(TransformStreamDefaultController::Slot_TransformAlgorithm,
                             UndefinedValue());
    controller->setFixedSlot(TransformStreamDefaultController::Slot_FlushAlgorithm,
                             UndefinedValue());
    controller->setFixedSlot(TransformStreamDefaultController::Slot_SizeAlgorithm,
                             UndefinedValue());
    controller->setFixedSlot(TransformStreamDefaultController::Slot_PendingChunk,
                             UndefinedValue());
    stream->setFixedSlot(TransformStream::Slot_Controller, ObjectValue(*controller));

    RootedValue transformVal(cx);
    if (!GetProperty(cx, transformer, cx->names().transform, &transformVal))
        return false;
    if (transformVal.isObject()) {
        controller->setFixedSlot(TransformStreamDefaultController::Slot_TransformAlgorithm,
                                 transformVal);
    } else {
        RootedObject defaultTransform(cx,
            NewHandler(cx, TransformStreamDefaultTransformAlgorithm, controller));
        if (!defaultTransform)
            return false;
        controller->setFixedSlot(TransformStreamDefaultController::Slot_TransformAlgorithm,
                                 ObjectValue(*defaultTransform));
    }

    RootedValue flushVal(cx);
    if (!GetProperty(cx, transformer, cx->names().flush, &flushVal))
        return false;
    RootedValue cancelVal(cx);
    if (!GetProperty(cx, transformer, cx->names().cancel, &cancelVal))
        return false;
    controller->setFixedSlot(TransformStreamDefaultController::Slot_CancelAlgorithm,
                             cancelVal);

    if (flushVal.isObject())
        controller->setFixedSlot(TransformStreamDefaultController::Slot_FlushAlgorithm, flushVal);

    RootedValue startVal(cx);
    if (!GetProperty(cx, transformer, cx->names().start, &startVal))
        return false;

    RootedValue startResult(cx);
    if (startVal.isObject()) {
        RootedObject start(cx, &startVal.toObject());
        RootedValue startFn(cx, ObjectValue(*start));
        RootedValue controllerVal(cx, ObjectValue(*controller));
        if (!Call(cx, startFn, transformer, controllerVal, &startResult))
            return false;
    }

    RootedObject startPromise(cx, PromiseObject::unforgeableResolve(cx, startResult));
    if (!startPromise)
        return false;
    if (startVal.isObject()) {
        RootedValue startPromiseVal(cx, ObjectValue(*startPromise));
        stream->setStartPromise(startPromiseVal);
    }
    RootedObject onRejected(cx, NewHandler(cx, TransformStreamStartRejectedHandler, controller));
    if (!onRejected)
        return false;
    if (!JS::AddPromiseReactions(cx, startPromise, nullptr, onRejected))
        return false;

    args.rval().setObject(*stream);
    return true;
}

static bool
TransformStream_readable(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<TransformStream>(args.thisv())) {
        ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                          nullptr, "get readable", "");
        return false;
    }
    Rooted<TransformStream*> stream(cx, &args.thisv().toObject().as<TransformStream>());
    args.rval().set(stream->getFixedSlot(TransformStream::Slot_Readable));
    return true;
}

static bool
TransformStream_writable(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!Is<TransformStream>(args.thisv())) {
        ReportValueError3(cx, JSMSG_INCOMPATIBLE_PROTO, JSDVG_SEARCH_STACK, args.thisv(),
                          nullptr, "get writable", "");
        return false;
    }
    Rooted<TransformStream*> stream(cx, &args.thisv().toObject().as<TransformStream>());
    args.rval().set(stream->getFixedSlot(TransformStream::Slot_Writable));
    return true;
}

static const JSPropertySpec TransformStream_properties[] = {
    JS_PSG("readable", TransformStream_readable, 0),
    JS_PSG("writable", TransformStream_writable, 0),
    JS_PS_END
};

static const JSFunctionSpec TransformStream_methods[] = {
    JS_FS_END
};

static const JSPropertySpec TransformStreamDefaultController_properties[] = {
    JS_PSG("desiredSize", TransformStreamDefaultController_desiredSize, 0),
    JS_PS_END
};

static const JSFunctionSpec TransformStreamDefaultController_methods[] = {
    JS_FN("enqueue",   TransformStreamDefaultController_enqueue,   1, 0),
    JS_FN("error",     TransformStreamDefaultController_error,     1, 0),
    JS_FN("terminate", TransformStreamDefaultController_terminate, 0, 0),
    JS_FS_END
};

// Streams spec, 8.1. CompressionStream and 8.2. DecompressionStream.

enum CompressionStreamSlots {
    CompressionStreamSlot_TransformStream,
    CompressionStreamSlot_ZStream,
    CompressionStreamSlotCount
};

enum CompressionFormat {
    Format_Deflate,
    Format_DeflateRaw,
    Format_Gzip
};

static int
WindowBitsForFormat(uint32_t format)
{
    switch (format) {
      case Format_Deflate:
        return 15;
      case Format_DeflateRaw:
        return -15;
      case Format_Gzip:
        return 15 + 16;
    }
    MOZ_CRASH("unreachable");
}

static z_stream*
GetZStream(JSObject* obj)
{
    Value slot = obj->as<NativeObject>().getFixedSlot(CompressionStreamSlot_ZStream);
    if (slot.isUndefined())
        return nullptr;
    return static_cast<z_stream*>(slot.toPrivate());
}

static void
ReleaseZStream(JSObject* obj, bool decompress)
{
    NativeObject& self = obj->as<NativeObject>();
    z_stream* zs = GetZStream(obj);
    if (!zs)
        return;

    self.setFixedSlot(CompressionStreamSlot_ZStream, PrivateValue(nullptr));
    if (decompress)
        inflateEnd(zs);
    else
        deflateEnd(zs);
    js_delete(zs);
}

static void
CompressionStreamFinalize(FreeOp* fop, JSObject* obj)
{
    ReleaseZStream(obj, false);
}

static void
DecompressionStreamFinalize(FreeOp* fop, JSObject* obj)
{
    ReleaseZStream(obj, true);
}

static const ClassOps CompressionStreamClassOps = {
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    CompressionStreamFinalize, nullptr, nullptr, nullptr, nullptr
};

static const ClassOps DecompressionStreamClassOps = {
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    DecompressionStreamFinalize, nullptr, nullptr, nullptr, nullptr
};

// The transformer object handed to TransformStream. Its algorithms find the
// owning CompressionStream/DecompressionStream through the function's reserved
// slot, which survives `this` being rebound.
static NativeObject*
StreamFromAlgorithm(JSContext* cx, CallArgs& args)
{
    return &GetFunctionNativeReserved(&args.callee(), 0).toObject().as<NativeObject>();
}

static bool
EnqueueCompressedChunk(JSContext* cx, HandleValue controllerVal, const uint8_t* bytes, size_t length)
{
    if (length == 0)
        return true;

    Rooted<TransformStreamDefaultController*> controller(
        cx, &controllerVal.toObject().as<TransformStreamDefaultController>());

    RootedObject view(cx, JS_NewUint8Array(cx, length));
    if (!view)
        return false;

    {
        JS::AutoCheckCannotGC noGC(cx);
        bool sharedMemory;
        void* data = JS_GetArrayBufferViewData(view, &sharedMemory, noGC);
        memcpy(data, bytes, length);
    }

    RootedValue viewVal(cx, ObjectValue(*view));
    return TransformStreamDefaultControllerEnqueue(cx, controller, viewVal);
}

// Steps shared by both transform algorithms: validate the chunk and copy its
// bytes out, since enqueueing below can GC.
MOZ_MUST_USE static bool
CopyChunkBytes(JSContext* cx, HandleValue chunk, Vector<uint8_t>& bytes)
{
    if (!chunk.isObject()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
        return false;
    }

    RootedObject obj(cx, &chunk.toObject());
    const uint8_t* data;
    uint32_t length;

    // SharedArrayBuffer memory can't be pinned for the duration of the
    // transform, so the spec rejects it, and views over it.
    if (obj->is<SharedArrayBufferObject>()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
        return false;
    }

    if (obj->is<ArrayBufferObject>()) {
        if (JS_IsDetachedArrayBufferObject(obj)) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
            return false;
        }
        ArrayBufferObject& buffer = obj->as<ArrayBufferObject>();
        data = buffer.dataPointer();
        length = buffer.byteLength();
    } else if (obj->is<ArrayBufferViewObject>()) {
        bool sharedMemory = false;
        RootedObject buffer(cx, JS_GetArrayBufferViewBuffer(cx, obj, &sharedMemory));
        if (!buffer)
            return false;

        // `sharedMemory` is not reliable here, so test the buffer itself.
        if (sharedMemory || buffer->is<SharedArrayBufferObject>() ||
            JS_IsDetachedArrayBufferObject(buffer)) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
            return false;
        }

        JS::AutoCheckCannotGC noGC(cx);
        data = static_cast<const uint8_t*>(JS_GetArrayBufferViewData(obj, &sharedMemory, noGC));
        length = JS_GetArrayBufferViewByteLength(obj);
        return bytes.append(data, length);
    } else {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
        return false;
    }

    return bytes.append(data, length);
}

static bool
CompressionTransformAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedNativeObject self(cx, StreamFromAlgorithm(cx, args));
    RootedValue controller(cx, args.get(1));

    z_stream* zs = GetZStream(self);
    if (!zs) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
        return false;
    }

    RootedValue chunk(cx, args.get(0));
    Vector<uint8_t> input(cx);
    if (!CopyChunkBytes(cx, chunk, input))
        return false;

    uint8_t output[16384];
    zs->next_in = input.begin();
    zs->avail_in = input.length();

    do {
        zs->next_out = output;
        zs->avail_out = sizeof(output);

        int ret = deflate(zs, Z_NO_FLUSH);
        if (ret == Z_STREAM_ERROR) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
            return false;
        }

        size_t produced = sizeof(output) - zs->avail_out;
        if (!EnqueueCompressedChunk(cx, controller, output, produced))
            return false;
    } while (zs->avail_in > 0);

    args.rval().setUndefined();
    return true;
}

static bool
CompressionFlushAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedObject self(cx, StreamFromAlgorithm(cx, args));
    RootedValue controller(cx, args.get(0));

    z_stream* zs = GetZStream(self);
    if (!zs) {
        args.rval().setUndefined();
        return true;
    }

    uint8_t output[16384];
    for (;;) {
        zs->next_in = nullptr;
        zs->avail_in = 0;
        zs->next_out = output;
        zs->avail_out = sizeof(output);

        int ret = deflate(zs, Z_FINISH);
        if (ret == Z_STREAM_ERROR) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
            return false;
        }

        size_t produced = sizeof(output) - zs->avail_out;
        if (!EnqueueCompressedChunk(cx, controller, output, produced))
            return false;

        if (ret == Z_STREAM_END)
            break;
    }

    ReleaseZStream(self, false);
    args.rval().setUndefined();
    return true;
}

static bool
DecompressionTransformAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedObject self(cx, StreamFromAlgorithm(cx, args));
    RootedValue controller(cx, args.get(1));

    z_stream* zs = GetZStream(self);
    if (!zs) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
        return false;
    }

    RootedValue chunk(cx, args.get(0));
    Vector<uint8_t> input(cx);
    if (!CopyChunkBytes(cx, chunk, input))
        return false;

    uint8_t output[16384];
    zs->next_in = input.begin();
    zs->avail_in = input.length();

    do {
        zs->next_out = output;
        zs->avail_out = sizeof(output);

        int ret = inflate(zs, Z_NO_FLUSH);
        if (ret == Z_STREAM_ERROR || ret == Z_DATA_ERROR || ret == Z_NEED_DICT) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
            return false;
        }

        size_t produced = sizeof(output) - zs->avail_out;
        if (!EnqueueCompressedChunk(cx, controller, output, produced))
            return false;

        if (ret == Z_STREAM_END) {
            // Bytes past the end of the compressed stream are invalid.
            if (zs->avail_in > 0) {
                JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                          JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
                return false;
            }
            break;
        }
        // Only stop when nothing moved; otherwise keep feeding the remaining
        // input instead of dropping it.
        if (ret == Z_BUF_ERROR && produced == 0)
            break;
    } while (zs->avail_in > 0);

    args.rval().setUndefined();
    return true;
}

static bool
DecompressionFlushAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedObject self(cx, StreamFromAlgorithm(cx, args));
    RootedValue controller(cx, args.get(0));

    z_stream* zs = GetZStream(self);
    if (!zs) {
        args.rval().setUndefined();
        return true;
    }

    bool ended = false;
    uint8_t output[16384];
    for (;;) {
        zs->next_in = nullptr;
        zs->avail_in = 0;
        zs->next_out = output;
        zs->avail_out = sizeof(output);

        int ret = inflate(zs, Z_FINISH);
        if (ret == Z_STREAM_ERROR || ret == Z_DATA_ERROR || ret == Z_NEED_DICT) {
            JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                      JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
            return false;
        }

        size_t produced = sizeof(output) - zs->avail_out;
        if (!EnqueueCompressedChunk(cx, controller, output, produced))
            return false;

        if (ret == Z_STREAM_END) {
            ended = true;
            break;
        }
        if (ret == Z_BUF_ERROR || produced == 0)
            break;
    }

    // Truncated input never reaches the end of the stream. Trailing bytes are
    // already rejected by the transform step as soon as the end marker is seen.
    if (!ended) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_COMPRESSIONSTREAM_BAD_CHUNK);
        return false;
    }

    ReleaseZStream(self, true);
    args.rval().setUndefined();
    return true;
}

static bool
CompressionCancelAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    RootedObject self(cx, StreamFromAlgorithm(cx, args));
    ReleaseZStream(self, self->is<DecompressionStream>());
    args.rval().setUndefined();
    return true;
}

static bool
DefineStreamAlgorithm(JSContext* cx, HandleObject transformer, const char* name,
                      JSNative algorithm, unsigned nargs, HandleObject self)
{
    RootedObject fn(cx, NewFunctionWithReserved(cx, algorithm, nargs, 0, nullptr));
    if (!fn)
        return false;
    SetFunctionNativeReserved(fn, 0, ObjectValue(*self));
    RootedValue fnVal(cx, ObjectValue(*fn));
    return JS_DefineProperty(cx, transformer, name, fnVal, JSPROP_ENUMERATE);
}

static bool
CompressionStartAlgorithm(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    args.rval().setUndefined();
    return true;
}

MOZ_MUST_USE static bool
CompressionStreamConstruct(JSContext* cx, CallArgs& args, bool decompress)
{
    if (!ThrowIfNotConstructing(cx, args, decompress ? "DecompressionStream" : "CompressionStream"))
        return false;

    // Step: Let format be ? ToString(format).
    RootedString formatString(cx, ToString<CanGC>(cx, args.get(0)));
    if (!formatString)
        return false;
    RootedLinearString format(cx, formatString->ensureLinear(cx));
    if (!format)
        return false;

    // Step: Let format be the result of getting a supported format from format.
    uint32_t formatId;
    if (StringEqualsAscii(format, "deflate"))
        formatId = Format_Deflate;
    else if (StringEqualsAscii(format, "deflate-raw"))
        formatId = Format_DeflateRaw;
    else if (StringEqualsAscii(format, "gzip"))
        formatId = Format_Gzip;
    else {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_COMPRESSIONSTREAM_BAD_FORMAT);
        return false;
    }

    RootedObject proto(cx);
    RootedObject newTarget(cx, &args.newTarget().toObject());
    if (!GetPrototypeFromConstructor(cx, newTarget, &proto))
        return false;

    RootedNativeObject self(cx);
    if (decompress)
        self = NewObjectWithClassProto<DecompressionStream>(cx, proto);
    else
        self = NewObjectWithClassProto<CompressionStream>(cx, proto);
    if (!self)
        return false;

    self->setFixedSlot(CompressionStreamSlot_TransformStream, UndefinedValue());
    self->setFixedSlot(CompressionStreamSlot_ZStream, PrivateValue(nullptr));

    z_stream* zs = js_new<z_stream>();
    if (!zs)
        return false;
    memset(zs, 0, sizeof(z_stream));

    int windowBits = WindowBitsForFormat(formatId);
    int initResult = decompress
                     ? inflateInit2(zs, windowBits)
                     : deflateInit2(zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, windowBits, 8,
                                    Z_DEFAULT_STRATEGY);
    if (initResult != Z_OK) {
        if (decompress)
            inflateEnd(zs);
        else
            deflateEnd(zs);
        js_delete(zs);
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_COMPRESSIONSTREAM_BAD_FORMAT);
        return false;
    }

    self->setFixedSlot(CompressionStreamSlot_ZStream, PrivateValue(zs));

    RootedObject transformer(cx, NewObjectWithGivenProto<PlainObject>(cx, nullptr));
    if (!transformer)
        return false;
    if (!DefineStreamAlgorithm(cx, transformer, "start", CompressionStartAlgorithm, 1, self))
    {
        return false;
    }

    if (!DefineStreamAlgorithm(cx, transformer, "transform",
                               decompress ? DecompressionTransformAlgorithm
                                          : CompressionTransformAlgorithm, 2, self))
        return false;
    if (!DefineStreamAlgorithm(cx, transformer, "flush",
                               decompress ? DecompressionFlushAlgorithm
                                          : CompressionFlushAlgorithm, 1, self))
        return false;
    if (!DefineStreamAlgorithm(cx, transformer, "cancel", CompressionCancelAlgorithm, 1, self))
        return false;

    RootedObject transformCtor(cx);
    if (!JS_GetClassObject(cx, JSProto_TransformStream, &transformCtor))
        return false;
    RootedValue ctorVal(cx, ObjectValue(*transformCtor));

    Value argv[3] = { ObjectValue(*transformer), UndefinedValue(), UndefinedValue() };
    RootedObject streamObj(cx);
    if (!JS::Construct(cx, ctorVal,
                       JS::HandleValueArray::fromMarkedLocation(3, argv), &streamObj))
        return false;

    Rooted<TransformStream*> transformStream(cx, &streamObj->as<TransformStream>());
    self->setFixedSlot(CompressionStreamSlot_TransformStream, ObjectValue(*transformStream));

    args.rval().setObject(*self);
    return true;
}

bool
CompressionStream::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CompressionStreamConstruct(cx, args, false);
}

bool
DecompressionStream::constructor(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    return CompressionStreamConstruct(cx, args, true);
}

TransformStream*
CompressionStream::transformStream() const
{
    return &getFixedSlot(CompressionStreamSlot_TransformStream).toObject().as<TransformStream>();
}

TransformStream*
DecompressionStream::transformStream() const
{
    return &getFixedSlot(CompressionStreamSlot_TransformStream)
                .toObject().as<TransformStream>();
}

static bool
CompressionStream_readable(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!args.thisv().isObject() || !args.thisv().toObject().is<CompressionStream>()) {
        ReportArgTypeError(cx, "get CompressionStream.readable", "CompressionStream", args.thisv());
        return false;
    }
    Rooted<CompressionStream*> self(cx, &args.thisv().toObject().as<CompressionStream>());
    if (!self->getFixedSlot(CompressionStreamSlot_TransformStream).isObject()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
        return false;
    }
    args.rval().setObject(*self->transformStream()->readable());
    return true;
}

static bool
CompressionStream_writable(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!args.thisv().isObject() || !args.thisv().toObject().is<CompressionStream>()) {
        ReportArgTypeError(cx, "get CompressionStream.writable", "CompressionStream", args.thisv());
        return false;
    }
    Rooted<CompressionStream*> self(cx, &args.thisv().toObject().as<CompressionStream>());
    if (!self->getFixedSlot(CompressionStreamSlot_TransformStream).isObject()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
        return false;
    }
    args.rval().setObject(*self->transformStream()->writable());
    return true;
}

static bool
DecompressionStream_readable(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!args.thisv().isObject() || !args.thisv().toObject().is<DecompressionStream>()) {
        ReportArgTypeError(cx, "get DecompressionStream.readable", "DecompressionStream",
                           args.thisv());
        return false;
    }
    Rooted<DecompressionStream*> self(cx, &args.thisv().toObject().as<DecompressionStream>());
    if (!self->getFixedSlot(CompressionStreamSlot_TransformStream).isObject()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
        return false;
    }
    args.rval().setObject(*self->transformStream()->readable());
    return true;
}

static bool
DecompressionStream_writable(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    if (!args.thisv().isObject() || !args.thisv().toObject().is<DecompressionStream>()) {
        ReportArgTypeError(cx, "get DecompressionStream.writable", "DecompressionStream",
                           args.thisv());
        return false;
    }
    Rooted<DecompressionStream*> self(cx, &args.thisv().toObject().as<DecompressionStream>());
    if (!self->getFixedSlot(CompressionStreamSlot_TransformStream).isObject()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_TRANSFORMSTREAM_NO_LONGER_USABLE);
        return false;
    }
    args.rval().setObject(*self->transformStream()->writable());
    return true;
}

static const JSPropertySpec CompressionStream_properties[] = {
    JS_PSG("readable", CompressionStream_readable, 0),
    JS_PSG("writable", CompressionStream_writable, 0),
    JS_PS_END
};

static const JSFunctionSpec CompressionStream_methods[] = {
    JS_FS_END
};

static const JSPropertySpec DecompressionStream_properties[] = {
    JS_PSG("readable", DecompressionStream_readable, 0),
    JS_PSG("writable", DecompressionStream_writable, 0),
    JS_PS_END
};

static const JSFunctionSpec DecompressionStream_methods[] = {
    JS_FS_END
};

CLASS_SPEC(TransformStream, 0, TransformStream::SlotCount, 0, 0, JS_NULL_CLASS_OPS);
CLASS_SPEC(TransformStreamDefaultController, 0, TransformStreamDefaultController::SlotCount,
           0, 0, JS_NULL_CLASS_OPS);
CLASS_SPEC(CompressionStream, 1, CompressionStreamSlotCount, 0,
           JSCLASS_BACKGROUND_FINALIZE, &CompressionStreamClassOps);
CLASS_SPEC(DecompressionStream, 1, CompressionStreamSlotCount, 0,
           JSCLASS_BACKGROUND_FINALIZE, &DecompressionStreamClassOps);

} // namespace js

#undef CLASS_SPEC