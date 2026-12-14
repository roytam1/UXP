/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/dom/TextDecoderStream.h"

#include <stdint.h>

#include "jsfriendapi.h"
#include "mozilla/HoldDropJSObjects.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/TextDecoderBinding.h"
#include "mozilla/dom/TextDecoderStreamBinding.h"
#include "nsContentUtils.h"

namespace mozilla {
namespace dom {

// The algorithms find the owning TextDecoderStream through the function's
// reserved slots: slot 0 keeps the wrapper alive, slot 1 is the raw pointer.
static const uint32_t kDecoderReservedWrapper = 0;
static const uint32_t kDecoderReservedSelf = 1;

static TextDecoderStream*
DecoderStreamFromAlgorithm(JS::CallArgs& aArgs)
{
  return static_cast<TextDecoderStream*>(
      js::GetFunctionNativeReserved(&aArgs.callee(), kDecoderReservedSelf)
          .toPrivate());
}

static bool
DefineDecoderStreamAlgorithm(JSContext* aCx, JS::Handle<JSObject*> aTransformer,
                             const char* aName, JSNative aAlgorithm,
                             unsigned aNargs, JS::Handle<JSObject*> aWrapper,
                             TextDecoderStream* aSelf)
{
  JS::Rooted<JSObject*> fn(
      aCx, reinterpret_cast<JSObject*>(
               js::NewFunctionWithReserved(aCx, aAlgorithm, aNargs, 0, nullptr)));
  if (!fn) {
    return false;
  }
  js::SetFunctionNativeReserved(fn, kDecoderReservedWrapper,
                                JS::ObjectValue(*aWrapper));
  js::SetFunctionNativeReserved(fn, kDecoderReservedSelf,
                                JS::PrivateValue(aSelf));

  JS::Rooted<JS::Value> fnVal(aCx, JS::ObjectValue(*fn));
  return JS_DefineProperty(aCx, aTransformer, aName, fnVal, JSPROP_ENUMERATE);
}

static bool
EnqueueDecoderString(JSContext* aCx, JS::Handle<JS::Value> aController,
                     const nsAString& aOutput)
{
  JS::Rooted<JSString*> str(
      aCx, JS_NewUCStringCopyN(aCx, aOutput.Data(), aOutput.Length()));
  if (!str) {
    return false;
  }

  JS::Rooted<JSObject*> controller(aCx, &aController.toObject());
  JS::Rooted<JS::Value> out(aCx, JS::StringValue(str));
  JS::Rooted<JS::Value> ignored(aCx);
  return JS_CallFunctionName(aCx, controller, "enqueue",
                             JS::HandleValueArray(out), &ignored);
}

NS_IMPL_CYCLE_COLLECTION_CLASS(TextDecoderStream)
NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(TextDecoderStream)
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mGlobal)
  tmp->mTransformStream = nullptr;
  tmp->mReadableObj = nullptr;
  tmp->mWritableObj = nullptr;
  tmp->mReadable.Reset();
  tmp->mWritable.Reset();
  NS_IMPL_CYCLE_COLLECTION_UNLINK_PRESERVED_WRAPPER
NS_IMPL_CYCLE_COLLECTION_UNLINK_END
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN(TextDecoderStream)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mGlobal)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

NS_IMPL_CYCLE_COLLECTION_TRACE_BEGIN(TextDecoderStream)
  NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mTransformStream)
  NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mReadableObj)
  NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mWritableObj)
NS_IMPL_CYCLE_COLLECTION_TRACE_END

NS_IMPL_CYCLE_COLLECTING_ADDREF(TextDecoderStream)
NS_IMPL_CYCLE_COLLECTING_RELEASE(TextDecoderStream)

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(TextDecoderStream)
  NS_WRAPPERCACHE_INTERFACE_MAP_ENTRY
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END

TextDecoderStream::TextDecoderStream(nsIGlobalObject* aGlobal,
                                     TextDecoder* aDecoder)
  : mGlobal(aGlobal)
  , mDecoder(aDecoder)
  , mTransformStream(nullptr)
  , mReadableObj(nullptr)
  , mWritableObj(nullptr)
{
}

void
TextDecoderStream::Init()
{
  mozilla::HoldJSObjects(this);
}

TextDecoderStream::~TextDecoderStream()
{
  mozilla::DropJSObjects(this);
}

JSObject*
TextDecoderStream::WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto)
{
  return TextDecoderStreamBinding::Wrap(aCx, this, aGivenProto);
}

already_AddRefed<TextDecoderStream>
TextDecoderStream::Constructor(const GlobalObject& aGlobal,
                               const nsAString& aLabel,
                               const TextDecoderOptions& aOptions,
                               ErrorResult& aRv)
{
  JSContext* cx = aGlobal.Context();
  nsCOMPtr<nsIGlobalObject> global =
      do_QueryInterface(aGlobal.GetAsSupports());
  if (!global) {
    aRv.Throw(NS_ERROR_FAILURE);
    return nullptr;
  }

  // The decoder first, so an invalid label throws from the constructor.
  nsAutoPtr<TextDecoder> decoder(
      TextDecoder::Constructor(aGlobal, aLabel, aOptions, aRv));
  if (aRv.Failed()) {
    return nullptr;
  }

  RefPtr<TextDecoderStream> self =
      new TextDecoderStream(global, decoder.forget());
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

  if (!DefineDecoderStreamAlgorithm(cx, transformer, "start",
                                    TextDecoderStream::Start, 1, selfObj,
                                    self) ||
      !DefineDecoderStreamAlgorithm(cx, transformer, "transform",
                                    TextDecoderStream::Transform, 2, selfObj,
                                    self) ||
      !DefineDecoderStreamAlgorithm(cx, transformer, "flush",
                                    TextDecoderStream::Flush, 1, selfObj,
                                    self) ||
      !DefineDecoderStreamAlgorithm(cx, transformer, "cancel",
                                    TextDecoderStream::Cancel, 1, selfObj,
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
TextDecoderStream::Start(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  args.rval().setUndefined();
  return true;
}

bool
TextDecoderStream::Transform(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  TextDecoderStream* self = DecoderStreamFromAlgorithm(args);
  JS::Rooted<JS::Value> controller(aCx, args.get(1));

  ErrorResult rv;
  nsAutoString output;
  JS::Rooted<JS::Value> chunk(aCx, args.get(0));

  if (chunk.isUndefined()) {
    self->mDecoder->Decode(nullptr, 0, true, output, rv);
  } else if (chunk.isObject()) {
    JS::Rooted<JSObject*> obj(aCx, &chunk.toObject());
    JS::AutoCheckCannotGC noGC(aCx);
    bool shared = false;
    const char* data = nullptr;
    uint32_t length = 0;

    if (JS_IsArrayBufferObject(obj)) {
      if (JS_IsDetachedArrayBufferObject(obj)) {
        rv.Throw(NS_ERROR_DOM_TYPE_MISMATCH_ERR);
      } else {
        length = JS_GetArrayBufferByteLength(obj);
        data = reinterpret_cast<const char*>(
            JS_GetArrayBufferData(obj, &shared, noGC));
      }
    } else if (JS_IsArrayBufferViewObject(obj)) {
      length = JS_GetArrayBufferViewByteLength(obj);
      data = static_cast<const char*>(
          JS_GetArrayBufferViewData(obj, &shared, noGC));
    } else {
      rv.Throw(NS_ERROR_DOM_TYPE_MISMATCH_ERR);
    }

    if (!rv.Failed()) {
      if (length > INT32_MAX) {
        rv.Throw(NS_ERROR_DOM_TYPE_MISMATCH_ERR);
      } else {
        self->mDecoder->Decode(data, static_cast<int32_t>(length), true,
                               output, rv);
      }
    }
  } else {
    rv.Throw(NS_ERROR_DOM_TYPE_MISMATCH_ERR);
  }

  if (rv.Failed()) {
    Throw(aCx, rv.StealNSResult());
    return false;
  }

  if (!EnqueueDecoderString(aCx, controller, output)) {
    return false;
  }

  args.rval().setUndefined();
  return true;
}

bool
TextDecoderStream::Flush(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  TextDecoderStream* self = DecoderStreamFromAlgorithm(args);
  JS::Rooted<JS::Value> controller(aCx, args.get(0));

  ErrorResult rv;
  nsAutoString output;
  self->mDecoder->Decode(nullptr, 0, false, output, rv);
  if (rv.Failed()) {
    Throw(aCx, rv.StealNSResult());
    return false;
  }

  if (!output.IsEmpty() && !EnqueueDecoderString(aCx, controller, output)) {
    return false;
  }

  args.rval().setUndefined();
  return true;
}

bool
TextDecoderStream::Cancel(JSContext* aCx, unsigned aArgc, JS::Value* aVp)
{
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  TextDecoderStream* self = DecoderStreamFromAlgorithm(args);

  // Drop any partial-sequence state so the decoder can't be resumed.
  IgnoredErrorResult rv;
  nsAutoString discarded;
  self->mDecoder->Decode(nullptr, 0, false, discarded, rv);

  args.rval().setUndefined();
  return true;
}

} // namespace dom
} // namespace mozilla