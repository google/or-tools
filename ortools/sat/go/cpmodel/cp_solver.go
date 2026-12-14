// Copyright 2010-2025 Google LLC
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

package cpmodel

import (
	"context"
	"fmt"
	"runtime/cgo"
	"sync"
	"unsafe"

	"google.golang.org/protobuf/proto"

	cmpb "github.com/google/or-tools/ortools/sat/proto/cpmodel"
	sppb "github.com/google/or-tools/ortools/sat/proto/satparameters"
)

/*
#include <stdlib.h> // for free
#include <stdint.h>
#include "ortools/sat/c_api/cp_solver_c.h"

extern void goCpSolverLogCallback(uintptr_t user_data, char* message, int message_len);

static void callGoLogCallback(void* user_data, const char* message, int message_len) {
  goCpSolverLogCallback((uintptr_t)user_data, (char*)message, message_len);
}

static void setGoLogCallback(void* cenv, uintptr_t handle) {
  SolveCpSetLogCallback(cenv, callGoLogCallback, (void*)handle);
}
*/
import "C"

// SolveCpModel solves a CP Model with the given input proto and returns a CPSolverResponse.
func SolveCpModel(input *cmpb.CpModelProto) (*cmpb.CpSolverResponse, error) {
	return SolveCpModelWithParameters(input, nil)
}

// SolveCpModelWithParameters solves a CP Model with the given input proto and solver
// parameters and returns a CPSolverResponse.
func SolveCpModelWithParameters(input *cmpb.CpModelProto, params *sppb.SatParameters) (*cmpb.CpSolverResponse, error) {
	// Transform `input` into bytes.
	bReq, err := proto.Marshal(input)
	if err != nil {
		return nil, fmt.Errorf("marshaling `input` failed: %w", err)
	}
	cReq := C.CBytes(bReq)
	defer C.free(cReq)

	// Transform `params` into bytes.
	bParams, err := proto.Marshal(params)
	if err != nil {
		return nil, fmt.Errorf("marshaling `params` failed: %w", err)
	}
	cParams := C.CBytes(bParams)
	defer C.free(cParams)

	var cRes unsafe.Pointer
	var cResLen C.int
	C.SolveCpModelWithParameters(cReq, C.int(len(bReq)), cParams, C.int(len(bParams)), &cRes, &cResLen)
	defer C.free(cRes)

	// Transform `cRes` into the Go response proto.
	bRes := C.GoBytes(cRes, cResLen)
	res := &cmpb.CpSolverResponse{}
	if err = proto.Unmarshal(bRes, res); err != nil {
		return nil, fmt.Errorf("unmarshaling `bRes` failed: %w", err)
	}

	return res, nil
}

// SolveOptions configures optional runtime hooks for SolveCpModelWithOptions.
type SolveOptions struct {
	// LogCallback receives each solver log message when
	// SatParameters.LogSearchProgress is enabled. Invocations are serialized.
	// Callers that do not also want stdout output should set
	// SatParameters.LogToStdout to false.
	LogCallback func(string)
}

// SolveCpModelInterruptibleWithParameters solves a CP Model with the given input proto
// and parameters and returns a CPSolverResponse. The solve can be interrupted by calling
// the `stopSearch`.
func SolveCpModelInterruptibleWithParameters(input *cmpb.CpModelProto, params *sppb.SatParameters, interrupt <-chan struct{}) (*cmpb.CpSolverResponse, error) {
	ctx := context.Background()
	if interrupt != nil {
		var cancel context.CancelFunc
		ctx, cancel = context.WithCancel(ctx)
		defer cancel()
		select {
		case <-interrupt:
			cancel()
		default:
			done := make(chan struct{})
			defer close(done)
			go func() {
				select {
				case <-interrupt:
					cancel()
				case <-done:
				}
			}()
		}
	}
	return SolveCpModelWithOptions(ctx, input, params, SolveOptions{})
}

// SolveCpModelWithOptions solves a CP Model with the given context, input
// proto, parameters, and runtime options. Cancelling ctx stops the search.
func SolveCpModelWithOptions(ctx context.Context, input *cmpb.CpModelProto, params *sppb.SatParameters, opts SolveOptions) (*cmpb.CpSolverResponse, error) {
	var logHandle cgo.Handle
	if opts.LogCallback != nil {
		logHandle = cgo.NewHandle(&logCallbackState{fn: opts.LogCallback})
		// Delete logHandle after env.delete() destroys the C++ Model so no
		// callback can fire after the handle is invalidated.
		defer logHandle.Delete()
	}

	// Create the environment for interrupting solves and registering callbacks.
	env := newEnvWrapper()
	defer env.delete()

	if opts.LogCallback != nil {
		C.setGoLogCallback(env.ptr, C.uintptr_t(logHandle))
	}

	// Transform `input` into bytes.
	bReq, err := proto.Marshal(input)
	if err != nil {
		return nil, err
	}
	cReq := C.CBytes(bReq)
	defer C.free(cReq)

	// Transform `params` input bytes.
	bParams, err := proto.Marshal(params)
	if err != nil {
		return nil, err
	}
	cParams := C.CBytes(bParams)
	defer C.free(cParams)

	if ctx != nil {
		if ch := ctx.Done(); ch != nil {
			solveDone := make(chan struct{})
			defer close(solveDone)
			// Wait for either the solve to finish or the context to be cancelled.
			go func() {
				select {
				case <-ch:
					env.stopSearch()
				case <-solveDone:
				}
			}()

			// We want to make sure we stop the search before we call the solver.
			// We can't trust the scheduler to execute the previous goroutine
			// immediately, even calling `runtime.Gosched()` (the unit test failed
			// 3 out of 1000 times when doing so).
			select {
			case <-ch:
				env.stopSearch()
			default:
			}
		}
	}

	var cRes unsafe.Pointer
	var cResLen C.int
	C.SolveCpInterruptible(env.ptr, cReq, C.int(len(bReq)), cParams, C.int(len(bParams)), &cRes, &cResLen)
	defer C.free(cRes)

	// Transform `cRes` into the Go response proto.
	bRes := C.GoBytes(cRes, cResLen)
	result := &cmpb.CpSolverResponse{}
	if err = proto.Unmarshal(bRes, result); err != nil {
		return nil, fmt.Errorf("unmarshaling `bRes` failed: %w", err)
	}

	return result, nil
}

// envWrapper keeps a pointer on a C++ Model instance.
type envWrapper struct {
	mutex sync.Mutex
	ptr   unsafe.Pointer // Guarded by mutex.
}

// newEnvWrapper returns a new instance of a C++ Model.
//
// The returned object must be destroyed with delete() for the C++ object not to
// leak.
//
// This object is thread-safe: delete() and stopSearch() can be called
// concurrently.
func newEnvWrapper() *envWrapper {
	return &envWrapper{
		ptr: C.SolveCpNewEnv(),
	}
}

// stopSearch triggers the C++ SolveCpStopSearch method with the environment.
//
// If the environment has been deleted this has no effect.
func (intr *envWrapper) stopSearch() {
	intr.mutex.Lock()
	defer intr.mutex.Unlock()
	if uintptr(intr.ptr) != 0 {
		C.SolveCpStopSearch(intr.ptr)
	}
}

// delete deletes the underlying C++ object.
//
// Calling it multiple times has not effect.
func (intr *envWrapper) delete() {
	intr.mutex.Lock()
	defer intr.mutex.Unlock()
	// We don't test that intr.ptr is not nullptr here since C++ `delete` can be
	// called with nullptr.
	C.SolveCpDestroyEnv(intr.ptr)
	intr.ptr = unsafe.Pointer(uintptr(0))
}

// SolutionBooleanValue returns the value of BoolVar `bv` in the response.
func SolutionBooleanValue(r *cmpb.CpSolverResponse, bv BoolVar) bool {
	return bv.evaluateSolutionValue(r) != 0
}

// SolutionIntegerValue returns the value of LinearArgument `la` in the response.
func SolutionIntegerValue(r *cmpb.CpSolverResponse, la LinearArgument) int64 {
	return la.evaluateSolutionValue(r)
}
