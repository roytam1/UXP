/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_TextEncoderStream_h
#define mozilla_dom_TextEncoderStream_h

#include "js/HeapAPI.h"
#include "js/RootingAPI.h"
#include "js/TypeDecls.h"
#include "mozilla/Attributes.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/dom/BindingDeclarations.h"
#include "mozilla/dom/ReadableStream.h"
#include "mozilla/dom/WritableStream.h"
#include "nsAutoPtr.h"
#include "nsCycleCollectionParticipant.h"
#include "nsWrapperCache.h"

namespace mozilla {
namespace dom {

class TextEncoder;

class TextEncoderStream final : public nsISupports, public nsWrapperCache
{
public:
  NS_DECL_CYCLE_COLLECTING_ISUPPORTS
  NS_DECL_CYCLE_COLLECTION_SCRIPT_HOLDER_CLASS(TextEncoderStream)

  TextEncoderStream(nsIGlobalObject* aGlobal, TextEncoder* aEncoder);

  void Init();

  nsIGlobalObject* GetParentObject() const { return mGlobal; }

  virtual JSObject* WrapObject(JSContext* aCx,
                               JS::Handle<JSObject*> aGivenProto) override;

  static already_AddRefed<TextEncoderStream> Constructor(
      const GlobalObject& aGlobal, ErrorResult& aRv);

  void GetEncoding(nsString& aRetVal) const { aRetVal.AssignLiteral("utf-8"); }

  void GetReadable(JSContext* aCx, JS::MutableHandle<JSObject*> aRetVal)
  {
    if (!mReadable.inited() || !mReadable.WrapIntoNewCompartment(aCx)) {
      aRetVal.set(nullptr);
      return;
    }
    mReadableObj = mReadable.Obj();
    aRetVal.set(mReadable.Obj());
  }

  void GetWritable(JSContext* aCx, JS::MutableHandle<JSObject*> aRetVal)
  {
    if (!mWritable.WrapIntoNewCompartment(aCx)) {
      aRetVal.set(nullptr);
      return;
    }
    mWritableObj = mWritable.Obj();
    aRetVal.set(mWritable.Obj());
  }

  static bool Start(JSContext* aCx, unsigned aArgc, JS::Value* aVp);
  static bool Transform(JSContext* aCx, unsigned aArgc, JS::Value* aVp);
  static bool Flush(JSContext* aCx, unsigned aArgc, JS::Value* aVp);
  static bool Cancel(JSContext* aCx, unsigned aArgc, JS::Value* aVp);

private:
  ~TextEncoderStream();

  nsCOMPtr<nsIGlobalObject> mGlobal;
  nsAutoPtr<TextEncoder> mEncoder;
  JS::Heap<JSObject*> mTransformStream;
  ReadableStream mReadable;
  WritableStream mWritable;
  JS::Heap<JSObject*> mReadableObj;
  JS::Heap<JSObject*> mWritableObj;

  char16_t mPendingHighSurrogate = 0;
};

} // namespace dom
} // namespace mozilla

#endif // mozilla_dom_TextEncoderStream_h