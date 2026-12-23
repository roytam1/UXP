/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "AbortSignal.h"

#include "mozilla/HoldDropJSObjects.h"
#include "mozilla/dom/AbortSignalBinding.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/DOMException.h"
#include "mozilla/dom/Element.h"
#include "mozilla/dom/Event.h"
#include "mozilla/dom/ScriptSettings.h"
#include "mozilla/dom/Timeout.h"
#include "mozilla/dom/ToJSValue.h"
#include "nsITimeoutHandler.h"
#include "nsCycleCollectionParticipant.h"
#include "nsContentUtils.h"
#include "nsGlobalWindow.h"
#include "nsITimer.h"
#include "nsPIDOMWindow.h"
#include "xpcpublic.h"

namespace mozilla {
namespace dom {

// AbortSignalImpl
// ----------------------------------------------------------------------------

AbortSignalImpl::AbortSignalImpl(SignalAborted aAborted,
                                 JS::Handle<JS::Value> aReason)
  : mReason(aReason)
  , mAborted(aAborted)
{
  MOZ_ASSERT_IF(!mReason.isUndefined(), Aborted());
}

bool
AbortSignalImpl::Aborted() const
{
  return mAborted == SignalAborted::Yes;
}

void
AbortSignalImpl::GetReason(JSContext* aCx, JS::MutableHandle<JS::Value> aReason)
{
  aReason.set(JS::UndefinedValue());
  if (!Aborted()) {
    return;
  }
  MaybeAssignAbortError(aCx);
  aReason.set(mReason);
}

JS::Value
AbortSignalImpl::RawReason() const
{
  return mReason.get();
}

// https://dom.spec.whatwg.org/#abortsignal-signal-abort
void
AbortSignalImpl::SignalAbort(JS::Handle<JS::Value> aReason)
{
  // Step 1: If signal is aborted, then return.
  if (Aborted()) {
    return;
  }

  // Step 2: Set signal's abort reason to reason if it is given; otherwise to
  // a new "AbortError" DOMException.
  //
  // (But given AbortSignalImpl is supposed to run without JS context, the
  // DOMException creation is deferred to the getter.)
  SetAborted(aReason);

  // Step 3 - 6
  SignalAbortWithDependents();
}

void
AbortSignalImpl::SignalAbortWithDependents()
{
  // AbortSignalImpl cannot have dependents, so just run abort steps for
  // itself.
  RunAbortSteps();
}

// https://dom.spec.whatwg.org/#run-the-abort-steps
// This skips event firing as AbortSignalImpl is not supposed to be exposed to
// JS. It's done instead in AbortSignal::RunAbortSteps.
void
AbortSignalImpl::RunAbortSteps()
{
  // Step 1: For each algorithm of signal's abort algorithms: run algorithm.
  //
  // When there are multiple followers, the follower removal algorithm could
  // be invoked in an earlier algorithm to remove a later algorithm, so
  // |mFollowers| must be a |nsTObserverArray| to defend against mutation.
  nsTObserverArray<RefPtr<AbortFollower>>::ForwardIterator iter(mFollowers);
  while (iter.HasMore()) {
    RefPtr<AbortFollower>& follower = iter.GetNext();
    MOZ_ASSERT(follower->mFollowingSignal == this);
    follower->RunAbortAlgorithm();
  }

  // Step 2: Empty signal's abort algorithms.
  UnlinkFollowers();
}

void
AbortSignalImpl::SetAborted(JS::Handle<JS::Value> aReason)
{
  mAborted = SignalAborted::Yes;
  mReason = aReason;
}

void
AbortSignalImpl::Traverse(AbortSignalImpl* aSignal,
                          nsCycleCollectionTraversalCallback& cb)
{
  ImplCycleCollectionTraverse(cb, aSignal->mFollowers, "mFollowers", 0);
}

void
AbortSignalImpl::Unlink(AbortSignalImpl* aSignal)
{
  aSignal->mReason.setUndefined();
  aSignal->UnlinkFollowers();
}

void
AbortSignalImpl::MaybeAssignAbortError(JSContext* aCx)
{
  MOZ_ASSERT(Aborted());
  if (!mReason.isUndefined()) {
    return;
  }

  JS::Rooted<JS::Value> exception(aCx);
  RefPtr<DOMException> dom = DOMException::Create(NS_ERROR_DOM_ABORT_ERR);

  if (NS_WARN_IF(!ToJSValue(aCx, dom, &exception))) {
    return;
  }

  mReason.set(exception);
}

void
AbortSignalImpl::UnlinkFollowers()
{
  // Manually unlink all followers before destructing the array, or otherwise
  // the array will be accessed by Unfollow() while being destructed.
  nsTObserverArray<RefPtr<AbortFollower>>::ForwardIterator iter(mFollowers);
  while (iter.HasMore()) {
    RefPtr<AbortFollower>& follower = iter.GetNext();
    follower->mFollowingSignal = nullptr;
  }
  mFollowers.Clear();
}

// AbortSignal
// ----------------------------------------------------------------------------

// Declared here rather than beside its definition further down: AbortSignal's
// cycle collection macros below need the complete type in order to traverse
// mTimeoutHandler, and without that edge the signal/handler pair is seen as
// externally referenced and is never collected.
class AbortTimeoutFires final : public nsITimerCallback
                              , public nsITimeoutHandler
{
public:
  NS_DECL_CYCLE_COLLECTING_ISUPPORTS
  NS_DECL_CYCLE_COLLECTION_CLASS_AMBIGUOUS(AbortTimeoutFires, nsITimerCallback)
  NS_DECL_NSITIMERCALLBACK

  // nsITimeoutHandler
  nsresult Call() override;
  void GetLocation(const char** aFileName, uint32_t* aLineNo,
                   uint32_t* aColumn) override;
  void MarkForCC() override;

  explicit AbortTimeoutFires(AbortSignal* aSignal)
    : mSignal(aSignal)
  {
  }

  // Called from AbortSignal's unlink and destructor.
  void ForgetSignal() { mSignal = nullptr; }

  RefPtr<AbortSignal> mSignal;

private:
  ~AbortTimeoutFires() {}

  void Abort();
};

NS_IMPL_CYCLE_COLLECTION_CLASS(AbortSignal)

NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN_INHERITED(AbortSignal,
                                                  DOMEventTargetHelper)
  AbortSignalImpl::Traverse(static_cast<AbortSignalImpl*>(tmp), cb);
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mDependentSignals)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mDependentOn)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mTimeoutHandler)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN_INHERITED(AbortSignal,
                                                DOMEventTargetHelper)
  // Retract this from every parent before dropping the back-pointers, or the
  // parent keeps a strong ref to an already-unlinked signal.
  for (const RefPtr<AbortSignal>& parent : tmp->mDependentOn) {
    for (uint32_t i = 0; i < parent->mDependentSignals.Length(); ) {
      if (parent->mDependentSignals[i] == tmp) {
        parent->mDependentSignals.RemoveElementAt(i);
      } else {
        ++i;
      }
    }
  }
  AbortSignalImpl::Unlink(static_cast<AbortSignalImpl*>(tmp));
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mDependentSignals)
  tmp->ReleaseTimeout();
NS_IMPL_CYCLE_COLLECTION_UNLINK_END

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(AbortSignal)
NS_INTERFACE_MAP_END_INHERITING(DOMEventTargetHelper)

NS_IMPL_CYCLE_COLLECTION_TRACE_BEGIN_INHERITED(AbortSignal,
                                               DOMEventTargetHelper)
  NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mReason)
NS_IMPL_CYCLE_COLLECTION_TRACE_END

NS_IMPL_ADDREF_INHERITED(AbortSignal, DOMEventTargetHelper)
NS_IMPL_RELEASE_INHERITED(AbortSignal, DOMEventTargetHelper)

already_AddRefed<AbortSignal>
AbortSignal::Create(nsIGlobalObject* aGlobalObject, SignalAborted aAborted,
                    JS::Handle<JS::Value> aReason)
{
  RefPtr<AbortSignal> signal = new AbortSignal(aGlobalObject, aAborted, aReason);
  signal->Init();
  return signal.forget();
}

void
AbortSignal::Init()
{
  // Init is used to separate this HoldJSObjects call from the constructor.
  //
  // We can't call HoldJSObjects in the constructor because it'll addref
  // `this` before the vtable is set up properly, so the parent type gets
  // stored in the CC participant table.
  mozilla::HoldJSObjects(this);
}

AbortSignal::AbortSignal(nsIGlobalObject* aGlobalObject, SignalAborted aAborted,
                         JS::Handle<JS::Value> aReason)
  : DOMEventTargetHelper(aGlobalObject)
  , AbortSignalImpl(aAborted, aReason)
  , mDependent(false)
  , mTimeoutId(0)
{
}

AbortSignal::~AbortSignal()
{
  ReleaseTimeout();
  mozilla::DropJSObjects(this);
}

void
AbortSignal::ReleaseTimeout()
{
  if (mTimeoutTimer) {
    mTimeoutTimer->Cancel();
    mTimeoutTimer = nullptr;
  }
  if (mTimeoutId) {
    nsIGlobalObject* global = GetOwnerGlobal();
    nsGlobalWindow* window =
      global ? xpc::WindowOrNull(global->GetGlobalJSObject()) : nullptr;
    if (window) {
      window->ClearTimeoutOrInterval(mTimeoutId,
                                     Timeout::Reason::eTimeoutOrInterval);
    }
    mTimeoutId = 0;
  }
  if (mTimeoutHandler) {
    mTimeoutHandler->ForgetSignal();
    mTimeoutHandler = nullptr;
  }
}

JSObject*
AbortSignal::WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto)
{
  return AbortSignalBinding::Wrap(aCx, this, aGivenProto);
}

already_AddRefed<AbortSignal>
AbortSignal::Abort(GlobalObject& aGlobal, JS::Handle<JS::Value> aReason)
{
  nsCOMPtr<nsIGlobalObject> global = do_QueryInterface(aGlobal.GetAsSupports());

  RefPtr<AbortSignal> abortSignal =
    AbortSignal::Create(global, SignalAborted::Yes, aReason);
  return abortSignal.forget();
}

NS_IMPL_CYCLE_COLLECTION_CLASS(AbortTimeoutFires)

NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN(AbortTimeoutFires)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mSignal)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(AbortTimeoutFires)
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mSignal)
NS_IMPL_CYCLE_COLLECTION_UNLINK_END

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(AbortTimeoutFires)
  NS_INTERFACE_MAP_ENTRY(nsITimerCallback)
  NS_INTERFACE_MAP_ENTRY(nsITimeoutHandler)
  NS_INTERFACE_MAP_ENTRY_AMBIGUOUS(nsISupports, nsITimerCallback)
NS_INTERFACE_MAP_END

NS_IMPL_CYCLE_COLLECTING_ADDREF(AbortTimeoutFires)
NS_IMPL_CYCLE_COLLECTING_RELEASE(AbortTimeoutFires)

NS_IMETHODIMP
AbortTimeoutFires::Notify(nsITimer* aTimer)
{
  (void)aTimer;
  Abort();
  return NS_OK;
}

nsresult
AbortTimeoutFires::Call()
{
  Abort();
  return NS_OK;
}

void
AbortTimeoutFires::GetLocation(const char** aFileName, uint32_t* aLineNo,
                               uint32_t* aColumn)
{
  *aFileName = "";
  *aLineNo = 0;
  *aColumn = 0;
}

void
AbortTimeoutFires::MarkForCC()
{
}

void
AbortTimeoutFires::Abort()
{
  RefPtr<AbortTimeoutFires> kungFuDeathGrip = this;
  RefPtr<AbortSignal> signal = mSignal;
  mSignal = nullptr;
  if (!signal) {
    return;
  }

  // UNLINK may already have torn the timeout down; nothing to abort then.
  if (signal->Aborted()) {
    return;
  }

  signal->mTimeoutTimer = nullptr;
  signal->mTimeoutHandler = nullptr;
  signal->mTimeoutId = 0;

  AutoJSAPI jsapi;
  if (NS_WARN_IF(!jsapi.Init(signal->GetOwnerGlobal()))) {
    signal->SignalAbort(JS::UndefinedHandleValue);
    return;
  }

  // https://dom.spec.whatwg.org/#dom-abortsignal-timeout Step 3
  JS::Rooted<JS::Value> exception(jsapi.cx());
  RefPtr<DOMException> dom = DOMException::Create(NS_ERROR_DOM_TIMEOUT_ERR);
  if (NS_WARN_IF(!ToJSValue(jsapi.cx(), dom, &exception))) {
    signal->SignalAbort(JS::UndefinedHandleValue);
    return;
  }

  signal->SignalAbort(exception);
}

already_AddRefed<AbortSignal>
AbortSignal::Timeout(GlobalObject& aGlobal, uint64_t aMilliseconds)
{
  nsCOMPtr<nsIGlobalObject> global = do_QueryInterface(aGlobal.GetAsSupports());

  // Step 1. Let signal be a new AbortSignal object.
  RefPtr<AbortSignal> signal =
    AbortSignal::Create(global, SignalAborted::No, JS::UndefinedHandleValue);

  if (!global) {
    return signal.forget();
  }

  RefPtr<AbortTimeoutFires> callback = new AbortTimeoutFires(signal);

  // Step 3. Run steps after a timeout given global, "AbortSignal-timeout",
  // milliseconds, and the following step: ...
  //
  // Queueing on the window rather than on a free-standing timer is what makes
  // the timeout die with the docshell.
  nsGlobalWindow* window = xpc::WindowOrNull(global->GetGlobalJSObject());
  if (window) {
    int32_t id = 0;
    if (NS_SUCCEEDED(window->SetTimeoutOrInterval(
          callback, static_cast<int32_t>(aMilliseconds), false,
          Timeout::Reason::eTimeoutOrInterval, &id))) {
      signal->mTimeoutHandler = callback;
      signal->mTimeoutId = id;
      return signal.forget();
    }
  }

  // Workers have no window.
  nsCOMPtr<nsITimer> timer = do_CreateInstance(NS_TIMER_CONTRACTID);
  if (timer &&
      NS_SUCCEEDED(timer->InitWithCallback(callback, aMilliseconds,
                                           nsITimer::TYPE_ONE_SHOT))) {
    signal->mTimeoutTimer = timer;
    signal->mTimeoutHandler = callback;
  }

  // Step 4. Return signal.
  return signal.forget();
}

already_AddRefed<AbortSignal>
AbortSignal::CreateFollowing(nsIGlobalObject* aGlobal, AbortSignal* aSignal)
{
  // Single-signal special case of
  // https://dom.spec.whatwg.org/#create-a-dependent-abort-signal
  RefPtr<AbortSignal> resultSignal =
    AbortSignal::Create(aGlobal, SignalAborted::No, JS::UndefinedHandleValue);

  if (aSignal->Aborted()) {
    // Step 2. Set resultSignal's abort reason to signal's abort reason and
    // return resultSignal.
    AutoJSAPI jsapi;
    if (!jsapi.Init(aGlobal)) {
      return resultSignal.forget();
    }
    JS::Rooted<JS::Value> reason(jsapi.cx());
    aSignal->GetReason(jsapi.cx(), &reason);
    resultSignal->SetAborted(reason);
    return resultSignal.forget();
  }

  // Step 3. Set resultSignal's dependent to true.
  resultSignal->mDependent = true;

  // Step 4.1. If signal is not dependent, make resultSignal dependent on it.
  resultSignal->MakeDependentOn(aSignal);

  return resultSignal.forget();
}

void
AbortSignal::MakeDependentOn(AbortSignal* aSignal)
{
  MOZ_ASSERT(mDependent);
  MOZ_ASSERT(aSignal);

  if (!aSignal->mDependentSignals.Contains(this)) {
    aSignal->mDependentSignals.AppendElement(this);
    mDependentOn.AppendElement(aSignal);
  }
}

void
AbortSignal::ForgetParent(AbortSignal* aParent)
{
  mDependentOn.RemoveElement(aParent);
}

// https://dom.spec.whatwg.org/#dom-abortsignal-throwifaborted
void
AbortSignal::ThrowIfAborted(JSContext* aCx, ErrorResult& aRv)
{
  aRv.MightThrowJSException();

  if (Aborted()) {
    JS::Rooted<JS::Value> reason(aCx);
    GetReason(aCx, &reason);
    aRv.ThrowJSException(aCx, reason);
  }
}

void
AbortSignal::ThrowIfAborted(ErrorResult& aRv)
{
  JSContext* cx = nsContentUtils::GetCurrentJSContext();
  if (!cx) {
    if (Aborted()) {
      aRv.ThrowDOMException(NS_ERROR_DOM_ABORT_ERR,
                            NS_LITERAL_CSTRING("The operation was aborted."));
    }
    return;
  }

  ThrowIfAborted(cx, aRv);
}

// Step 3 - 6 of https://dom.spec.whatwg.org/#abortsignal-signal-abort
void
AbortSignal::SignalAbortWithDependents()
{
  if (mTimeoutTimer) {
    mTimeoutTimer->Cancel();
    mTimeoutTimer = nullptr;
  }
  if (mTimeoutId) {
    nsIGlobalObject* global = GetOwnerGlobal();
    nsGlobalWindow* window =
      global ? xpc::WindowOrNull(global->GetGlobalJSObject()) : nullptr;
    if (window) {
      window->ClearTimeoutOrInterval(mTimeoutId,
                                     Timeout::Reason::eTimeoutOrInterval);
    }
    mTimeoutId = 0;
  }

  // Step 3: Let dependentSignalsToAbort be a new list.
  nsTArray<RefPtr<AbortSignal>> dependentSignalsToAbort;

  // mDependentSignals can go away after this function.
  nsTArray<RefPtr<AbortSignal>> dependentSignals;
  dependentSignals.SwapElements(mDependentSignals);

  // The swap empties the array these children point at, so drop the matching
  // back-pointers now rather than leaving them dangling until the next unlink.
  for (const RefPtr<AbortSignal>& dependentSignal : dependentSignals) {
    dependentSignal->ForgetParent(this);
  }

  if (!dependentSignals.IsEmpty()) {
    // (Prepare for step 4.1.1 which uses the reason of this. Cannot use
    // RawReason because that can cause constructing a new DOMException for
    // each dependent signal instead of sharing the single one.)
    AutoJSAPI jsapi;
    if (!jsapi.Init(GetOwnerGlobal())) {
      return;
    }
    JSContext* cx = jsapi.cx();
    JS::Rooted<JS::Value> reason(cx);
    GetReason(cx, &reason);

    // Step 4. For each dependentSignal of signal's dependent signals:
    for (const RefPtr<AbortSignal>& dependentSignal : dependentSignals) {
      // Step 4.1: If dependentSignal is not aborted, then:
      if (!dependentSignal->Aborted()) {
        // Step 4.1.1: Set dependentSignal's abort reason to signal's abort
        // reason.
        dependentSignal->SetAborted(reason);
        // Step 4.1.2: Append dependentSignal to dependentSignalsToAbort.
        dependentSignalsToAbort.AppendElement(dependentSignal);
      }
    }
  }

  // Step 5: Run the abort steps for signal.
  RunAbortSteps();

  // Step 6: For each dependentSignal of dependentSignalsToAbort, run the abort
  // steps for dependentSignal.
  //
  // UXP does not flatten nested dependents the way AbortSignal::any() does,
  // so recurse instead of only running this level's abort steps.
  for (const RefPtr<AbortSignal>& dependentSignal : dependentSignalsToAbort) {
    dependentSignal->SignalAbortWithDependents();
  }
}

// https://dom.spec.whatwg.org/#run-the-abort-steps
void
AbortSignal::RunAbortSteps()
{
  // Step 1 - 2:
  AbortSignalImpl::RunAbortSteps();

  // Step 3. Fire an event named abort at this signal.
  EventInit init;
  init.mBubbles = false;
  init.mCancelable = false;

  RefPtr<Event> event = Event::Constructor(this, NS_LITERAL_STRING("abort"), init);
  event->SetTrusted(true);

  bool dummy;
  DispatchEvent(event, &dummy);
}

bool
AbortSignal::Dependent() const
{
  return mDependent;
}

// AbortFollower
// ----------------------------------------------------------------------------

AbortFollower::~AbortFollower()
{
  Unfollow();
}

// https://dom.spec.whatwg.org/#abortsignal-add
void
AbortFollower::Follow(AbortSignalImpl* aSignal)
{
  MOZ_DIAGNOSTIC_ASSERT(aSignal);

  // Step 1.
  if (aSignal->Aborted()) {
    return;
  }

  Unfollow();

  // Step 2.
  mFollowingSignal = aSignal;
  MOZ_ASSERT(!aSignal->mFollowers.Contains(this));
  aSignal->mFollowers.AppendElement(this);
}

// https://dom.spec.whatwg.org/#abortsignal-remove
void
AbortFollower::Unfollow()
{
  if (mFollowingSignal) {
    // |Unfollow| is called by cycle-collection unlink code that runs in no
    // guaranteed order. So we can't, symmetric with |Follow| above, assert
    // that |this| will be found in |mFollowingSignal->mFollowers|.
    mFollowingSignal->mFollowers.RemoveElement(this);
    mFollowingSignal = nullptr;
  }
}

bool
AbortFollower::IsFollowing() const
{
  return !!mFollowingSignal;
}

} // namespace dom
} // namespace mozilla