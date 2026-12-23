/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/dom/TextEncoderStream.h"

#include "jsfriendapi.h"
#include "mozilla/HoldDropJSObjects.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/TextEncoder.h"
#include "mozilla/dom/TextEncoderBinding.h"
#include "mozilla/dom/TextEncoderStreamBinding.h"
#include "nsContentUtils.h"

namespace mozilla {
namespace dom {

static const uint32_t kEncoderReservedWrapper = 0;
static const uint32_t kEncoderReservedSelf = 1;

static TextEncoderStream*
EncoderStreamFromAlgorithm(JS::CallArgs& aArgs)
{
  return static_cast<TextEncoderStream*>(
      js::GetFunctionNativeReserved(&aArgs.callee(), kEncoderReservedSelf)
          .toPrivate());
}

static bool
DefineEncoderStreamAlgorithm(JSContext* aCx, JS::Handle<JSObject*> aTransformer,
                             const char* aName, JSNative aAlgorithm,
                             unsigned aNargs, JS::Handle<JSObject*> aWrapper,
                             TextEncoderStream* aSelf)
{
  JS::Rooted<JSObject*> fn(
      aCx, reinterpret_cast<JSObject*>(
               js::NewFunctionWithReserved(aCx, aAlgorithm, aNargs, 0, nullptr)));
  if (!fn) {
    return false;
  }
  js::SetFunctionNativeReserved(fn, kEncoderReservedWrapper,
                                JS::ObjectValue(*aWrapper));
  js::SetFunctionNativeReserved(fn, kEncoderReservedSelf,
                                JS::PrivateValue(aSelf));

  JS::Rooted<JS::Value> fnVal(aCx, JS::ObjectValue(*fn));
  return JS_DefineProperty(aCx, aTransformer, aName, fnVal, JSPROP_ENUMERATE);
}

NS_IMPL_CYCLE_COLLECTION_CLASS(TextEncoderStream)
NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(TextEncoderStream)
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mGlobal)
  tmp->mTransformStream = nullptr;
  tmp->mReadableObj = nullptr;
  tmp->mWritableObj = nullptr;
  tmp->mReadable.Reset();
  tmp->mWritable.Reset();
  NS_IMPL_CYCLE_COLLECTION_UNLINK_PRESERVED_WRAPPER
NS_IMPL_CYCLE_COLLECTION_UNLINK_END
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN(TextEncoderStream)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

NS_IMPL_CYCLE_COLLECTION_TRACE_BEGIN(TextEncoderStream)
  NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mTransformStream)
  NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mReadableObj)
  NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mWritableObj)
NS_IMPL_CYCLE_COLLECTION_TRACE_END

NS_IMPL_CYCLE_COLLECTING_ADDREF(TextEncoderStream)
NS_IMPL_CYCLE_COLLECTING_RELEASE(TextEncoderStream)

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(TextEncoderStream)
  NS_WRAPPERCACHE_INTERFACE_MAP_ENTRY
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END

TextEncoderStream::TextEncoderStream(nsIGlobalObject* aGlobal,
                                     TextEncoder* aEncoder)
  : mGlobal(aGlobal)
  , mEncoder(aEncoder)
  , mTransformStream(nullptr)
  , mReadableObj(nullptr)
  , mWritableObj(nullptr)
{
}

void
TextEncoderStream::Init()
{
  mozilla::HoldJSObjects(this);
}

TextEncoderStream::~TextEncoderStream()
{
  mozilla::DropJSObjects(this);
}

JSObject*
TextEncoderStream::WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto)
{
  return TextEncoderStreamBinding::Wrap(aCx, this, aGivenProto);
}

already_AddRefed<TextEncoderStream>
TextEncoderStream::Constructor(const GlobalObject& aGlobal, ErrorResult& aRv)
{
  JSContext* cx = aGlobal.Context();
  nsCOMPtr<nsIGlobalObject> global =
      do_QueryInterface(aGlobal.GetAsSupports());
  if (!global) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }

  nsAutoPtr<TextEncoder> encoder(TextEncoder::Constructor(aGlobal, aRv));
  if (aRv.Failed()) {
    return nullptr;
  }

  RefPtr<TextEncoderStream> self =
      new TextEncoderStream(global, encoder.forget());
  self->Init();

  JS::Rooted<JSObject*> selfObj(cx, self->WrapObject(cx, nullptr));
  if (!selfObj) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }

  JS::Rooted<JSObject*> transformer(cx, JS_NewObject(cx, nullptr));
  if (!transformer) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }

  if (!DefineEncoderStreamAlgorithm(cx, transformer, "start",
                                    TextEncoderStream::Start, 1, selfObj,
                                    self) ||
      !DefineEncoderStreamAlgorithm(cx, transformer, "transform",
                                    TextEncoderStream::Transform, 2, selfObj,
                                    self) ||
      !DefineEncoderStreamAlgorithm(cx, transformer, "flush",
                                    TextEncoderStream::Flush, 1, selfObj,
                                    self) ||
      !DefineEncoderStreamAlgorithm(cx, transformer, "cancel",
                                    TextEncoderStream::Cancel, 1, selfObj,
                                    self)) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }

  JS::Rooted<JSObject*> transformCtor(cx);
  if (!JS_GetClassObject(cx, JSProto_TransformStream, &transformCtor)) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }

  JS::Rooted<JS::Value> ctorVal(cx, JS::ObjectValue(*transformCtor));
  JS::Value argv[3] = { JS::ObjectValue(*transformer), JS::UndefinedValue(),
                        JS::UndefinedValue() };
  JS::Rooted<JSObject*> streamObj(cx);
  if (!JS::Construct(cx, ctorVal,
                     JS::HandleValueArray::fromMarkedLocation(3, argv),
                     &streamObj)) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }

  self->mTransformStream = streamObj;

  JS::Rooted<JS::Value> readableVal(cx);
  JS::Rooted<JS::Value> writableVal(cx);
  if (!JS_GetProperty(cx, streamObj, "readable", &readableVal) ||
      !JS_GetProperty(cx, streamObj, "writable", &writableVal)) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }
  self->mReadable.Init(&readableVal.toObject());
  self->mWritable.Init(&writableVal.toObject());
  self->mReadableObj = self->mReadable.Obj();
  self->mWritableObj = self->mWritable.Obj();

  return self.forget();
}

bool
TextEncoderStream::Start(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  args.rval().setUndefined();
  return true;
}

bool
TextEncoderStream::Transform(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  TextEncoderStream* self = EncoderStreamFromAlgorithm(args);
  JS::Rooted<JS::Value> controller(aCx, args.get(1));

  nsString chunk;
  if (!ConvertJSValueToString(aCx, args.get(0), eStringify, eStringify,
                              chunk)) {
    return false;
  }

  // An empty chunk is a no-op unless a surrogate is outstanding.
  if (chunk.IsEmpty() && !self->mPendingHighSurrogate) {
    args.rval().setUndefined();
    return true;
  }

  if (self->mPendingHighSurrogate) {
    chunk.Insert(self->mPendingHighSurrogate, 0);
    self->mPendingHighSurrogate = 0;
  }

  if (!chunk.IsEmpty()) {
    char16_t last = chunk.Last();
    if (NS_IS_HIGH_SURROGATE(last)) {
      self->mPendingHighSurrogate = last;
      chunk.Truncate(chunk.Length() - 1);
    }
  }

  if (chunk.IsEmpty()) {
    args.rval().setUndefined();
    return true;
  }

  JS::Rooted<JSObject*> encObj(aCx, self->WrapObject(aCx, nullptr));
  if (!encObj) {
    return false;
  }

  ErrorResult rv;
  JS::Rooted<JSObject*> bytesObj(aCx);
  self->mEncoder->Encode(aCx, encObj, chunk, &bytesObj, rv);
  if (rv.Failed()) {
    Throw(aCx, rv.StealNSResult());
    return false;
  }

  JS::Rooted<JS::Value> out(aCx, JS::ObjectValue(*bytesObj));
  JS::Rooted<JSObject*> controllerObj(aCx, &controller.toObject());
  JS::Rooted<JS::Value> ignored(aCx);
  if (!JS_CallFunctionName(aCx, controllerObj, "enqueue",
                           JS::HandleValueArray(out), &ignored)) {
    return false;
  }

  args.rval().setUndefined();
  return true;
}

bool
TextEncoderStream::Flush(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  TextEncoderStream* self = EncoderStreamFromAlgorithm(args);
  JS::Rooted<JS::Value> controller(aCx, args.get(0));

  // A dangling high surrogate becomes U+FFFD.
  if (!self->mPendingHighSurrogate) {
    args.rval().setUndefined();
    return true;
  }
  self->mPendingHighSurrogate = 0;

  JS::Rooted<JSObject*> encObj(aCx, self->WrapObject(aCx, nullptr));
  if (!encObj) {
    return false;
  }

  ErrorResult rv;
  JS::Rooted<JSObject*> bytesObj(aCx);
  self->mEncoder->Encode(aCx, encObj, NS_LITERAL_STRING("\uFFFD"),
                         &bytesObj, rv);
  if (rv.Failed()) {
    Throw(aCx, rv.StealNSResult());
    return false;
  }

  JS::Rooted<JS::Value> out(aCx, JS::ObjectValue(*bytesObj));
  JS::Rooted<JSObject*> controllerObj(aCx, &controller.toObject());
  JS::Rooted<JS::Value> ignored(aCx);
  if (!JS_CallFunctionName(aCx, controllerObj, "enqueue",
                           JS::HandleValueArray(out), &ignored)) {
    return false;
  }

  args.rval().setUndefined();
  return true;
}

bool
TextEncoderStream::Cancel(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  TextEncoderStream* self = EncoderStreamFromAlgorithm(args);
  self->mPendingHighSurrogate = 0;
  args.rval().setUndefined();
  return true;
}

} // namespace dom
} // namespace mozilla