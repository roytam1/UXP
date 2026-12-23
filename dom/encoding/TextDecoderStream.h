/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_TextDecoderStream_h
#define mozilla_dom_TextDecoderStream_h

#include "js/HeapAPI.h"
#include "js/RootingAPI.h"
#include "js/TypeDecls.h"
#include "mozilla/Attributes.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/dom/BindingDeclarations.h"
#include "mozilla/dom/ReadableStream.h"
#include "mozilla/dom/TextDecoder.h"
#include "mozilla/dom/WritableStream.h"
#include "nsAutoPtr.h"
#include "nsCycleCollectionParticipant.h"
#include "nsWrapperCache.h"

namespace mozilla {
namespace dom {

struct TextDecoderOptions;

class TextDecoderStream final : public nsISupports, public nsWrapperCache
{
public:
  NS_DECL_CYCLE_COLLECTING_ISUPPORTS
  NS_DECL_CYCLE_COLLECTION_SCRIPT_HOLDER_CLASS(TextDecoderStream)

  TextDecoderStream(nsIGlobalObject* aGlobal, TextDecoder* aDecoder);

  void Init();

  nsIGlobalObject* GetParentObject() const { return mGlobal; }

  virtual JSObject* WrapObject(JSContext* aCx,
                               JS::Handle<JSObject*> aGivenProto) override;

  static already_AddRefed<TextDecoderStream> Constructor(
      const GlobalObject& aGlobal, const nsAString& aLabel,
      const TextDecoderOptions& aOptions, ErrorResult& aRv);

  void GetEncoding(nsString& aRetVal) const { mDecoder->GetEncoding(aRetVal); }
  bool Fatal() const { return mDecoder->Fatal(); }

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
  ~TextDecoderStream();

  nsCOMPtr<nsIGlobalObject> mGlobal;
  nsAutoPtr<TextDecoder> mDecoder;
  JS::Heap<JSObject*> mTransformStream;
  ReadableStream mReadable;
  WritableStream mWritable;
  JS::Heap<JSObject*> mReadableObj;
  JS::Heap<JSObject*> mWritableObj;
};

} // namespace dom
} // namespace mozilla

#endif // mozilla_dom_TextDecoderStream_h