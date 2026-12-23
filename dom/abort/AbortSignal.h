/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_AbortSignal_h
#define mozilla_dom_AbortSignal_h

#include "mozilla/DOMEventTargetHelper.h"
#include "mozilla/dom/AbortFollower.h"

namespace mozilla {
namespace dom {

class AbortTimeoutFires;

// AbortSignal the spec concept includes the concept of a child signal
// "following" a parent signal -- internally, adding abort steps to the parent
// signal that will then signal abort on the child signal -- to propagate
// signaling abort from one signal to another. See
// <https://dom.spec.whatwg.org/#abortsignal-follow>.
//
// This requires that AbortSignal also inherit from AbortSignalImpl.
class AbortSignal final : public DOMEventTargetHelper, public AbortSignalImpl
{
public:
  NS_DECL_ISUPPORTS_INHERITED
  NS_DECL_CYCLE_COLLECTION_SCRIPT_HOLDER_CLASS_INHERITED(AbortSignal,
                                                         DOMEventTargetHelper)

  static already_AddRefed<AbortSignal> Create(nsIGlobalObject* aGlobalObject,
                                              SignalAborted aAborted,
                                              JS::Handle<JS::Value> aReason);

  JSObject*
  WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto) override;

  IMPL_EVENT_HANDLER(abort);

  static already_AddRefed<AbortSignal> Abort(GlobalObject& aGlobal,
                                             JS::Handle<JS::Value> aReason);

  static already_AddRefed<AbortSignal> Timeout(GlobalObject& aGlobal,
                                               uint64_t aMilliseconds);

  void
  ThrowIfAborted(JSContext* aCx, ErrorResult& aRv);

  // Overload for the WebIDL binding, which passes no context.
  void
  ThrowIfAborted(ErrorResult& aRv);

  // UXP has no AbortSignal.any(); this is its single-signal special case,
  // used by the Request constructor and Clone().
  static already_AddRefed<AbortSignal> CreateFollowing(nsIGlobalObject* aGlobal,
                                                       AbortSignal* aSignal);

  bool Dependent() const;

  friend class AbortTimeoutFires;

protected:
  AbortSignal(nsIGlobalObject* aGlobalObject, SignalAborted aAborted,
              JS::Handle<JS::Value> aReason);

  void Init();

  ~AbortSignal();

  void MakeDependentOn(AbortSignal* aSignal);

  void ForgetParent(AbortSignal* aParent);

  void ReleaseTimeout();

  void SignalAbortWithDependents() override;

  void RunAbortSteps() override;

  nsTArray<RefPtr<AbortSignal>> mDependentSignals;

  // The signals this one is dependent on, mirroring their mDependentSignals so
  // UNLINK can retract the entry instead of leaving a strong ref behind.
  nsTArray<RefPtr<AbortSignal>> mDependentOn;

  // Windows get a timeout on their own timer queue, so that it is destroyed
  // along with the docshell; workers fall back to a plain timer.
  nsCOMPtr<nsITimer> mTimeoutTimer;
  RefPtr<AbortTimeoutFires> mTimeoutHandler;
  int32_t mTimeoutId;

  bool mDependent;
};

} // namespace dom
} // namespace mozilla

#endif // mozilla_dom_AbortSignal_h