#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/sendfile.h>
#include <libgen.h>
#include <sys/resource.h>

#include "native.h"
#include "common.h"
#include "compiler.h"
#include "debug.h"
#include "object.h"
#include "memory.h"
#include "signals.h"
#include "vm.h"
#include "version.h"

// Cooperative event servicing for blocking native calls. The VM only checks
// timers/signals every N instructions, so a long blocking call would otherwise
// freeze them for its whole duration. These helpers poll in short slices and
// dispatch due timers and signals between slices.
#define SLOX_EVENT_SLICE_MS 20

static void sleepMsWithEvents(int64_t totalMs) {
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        serviceEvents();

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000
                        + (int64_t)(now.tv_nsec - start.tv_nsec) / 1000000;
        int64_t remaining = totalMs - elapsed;
        if (remaining <= 0) break;

        int64_t slice = remaining > SLOX_EVENT_SLICE_MS
            ? SLOX_EVENT_SLICE_MS
            : remaining;
        struct timespec req = {
            .tv_sec = (time_t)(slice / 1000),
            .tv_nsec = (long)(slice % 1000) * 1000000L
        };
        // EINTR is fine: the loop services events on the next iteration.
        nanosleep(&req, NULL);
    }
}

// poll() wrapper that services events every SLOX_EVENT_SLICE_MS.
// timeoutMs < 0 blocks until an fd is ready, 0 polls once, > 0 is an overall
// deadline.
static int pollWithEvents(struct pollfd* fds, nfds_t nfds, int timeoutMs) {
    struct timespec start;
    if (timeoutMs > 0) clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        int slice;

        if (timeoutMs < 0) {
            slice = SLOX_EVENT_SLICE_MS;
        } else if (timeoutMs == 0) {
            slice = 0;
        } else {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000
                            + (int64_t)(now.tv_nsec - start.tv_nsec) / 1000000;
            int64_t remaining = (int64_t)timeoutMs - elapsed;
            if (remaining <= 0) {
                slice = 0;
            } else {
                slice = remaining > SLOX_EVENT_SLICE_MS
                    ? SLOX_EVENT_SLICE_MS
                    : (int)remaining;
            }
        }

        int result = poll(fds, nfds, slice);
        int pollErrno = errno;
        serviceEvents();

        if (result > 0) return result;
        if (result < 0) {
            if (pollErrno == EINTR) continue;
            errno = pollErrno;
            return result;
        }

        // result == 0: this slice timed out.
        if (timeoutMs == 0) return 0;

        if (timeoutMs > 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000
                            + (int64_t)(now.tv_nsec - start.tv_nsec) / 1000000;
            if (elapsed >= timeoutMs) return 0;
        }
    }
}

// 1. Setup phase: Capture the original depth and current stack pointer
#define VM_CALLBACK_INIT(oldDepth, stackStart) \
    int oldDepth = vm.nativeExitDepth; \
    Value* stackStart = vm.stackTop

// 2. Execute phase: Tell the vm where to return when the callback yields
#define VM_CALLBACK_ENTER(priorFrame) \
    int priorFrame = vm.frameCount; \
    vm.nativeExitDepth = vm.frameCount

// 3. Error Guard: Abort immediately if the loop encountered a runtime panic
// or if the callback threw past its own frame. In the latter case the
// exception machinery has already installed a handler in an outer frame and
// fixed up the stack, so the native must return without touching either.
#define VM_CALLBACK_CHECK_ERROR(resultState, oldDepth, stackStart, priorFrame) \
    if ((resultState) == INTERPRET_RUNTIME_ERROR) { \
        while (vm.frameCount > (priorFrame)) { \
            CallFrame* frame = &vm.frames[vm.frameCount - 1]; \
            while (frame->deferHooks.count > 0) { \
                Value deferVal = frame->deferHooks.values[--frame->deferHooks.count]; \
                vmCall(AS_CLOSURE(deferVal), 0); \
            } \
            freeValueArray(&frame->deferHooks); \
            vm.frameCount--; \
        } \
        vm.stackTop = stackStart; \
        vm.nativeExitDepth = oldDepth; \
        return NIL_VAL; \
    } \
    if (vm.exceptionThrown) { \
        vm.nativeExitDepth = oldDepth; \
        return NIL_VAL; \
    }

// 4. Iteration reset: Clear the stack back to the stable start point for the next loop
#define VM_CALLBACK_RESET_STACK(stackStart) \
    vm.stackTop = stackStart

// 5. Final Teardown: Restore the exit depth before returning a final value
#define VM_CALLBACK_EXIT(oldDepth) \
    vm.nativeExitDepth = oldDepth

#define RUNTIME_ERROR(...) \
    do { \
        if (runtimeError(__VA_ARGS__)) { \
            unwindFramesForError(); \
            return INTERPRET_RUNTIME_ERROR; \
        } \
        frame = &vm.frames[vm.frameCount - 1]; \
    } while (false)

#define GET_GLOBAL(name, outValue) tableGet(&vm.globals, (name), (outValue))

void defineNativeClassConstant(ObjClass* klass, const char* name, Value value) {
    push(OBJ_VAL(copyString(name, (int)strlen(name))));
    tableSet(&klass->constants, AS_STRING(peek(0)), value);
    pop();
}

//= clock()
// Interface to c function clock(3)
Value clockNative(int argCount, Value* args) {
    return FLOAT_VAL((double)clock() / CLOCKS_PER_SEC);
}

//= str
// Converts current value to its string representation
// Requires:
//   Value: val
// Returns:
//   String: string value
Value strNative(int argCount, Value* args) {
    if (argCount != 1) return OBJ_VAL(copyString("", 0));

    Value result = valueToString(args[0]);
    if (!IS_STRING(result)) return NIL_VAL;

    return result;
}

//= typeof
// Gets class type of val
// Requires:
//   Value: val
// Returns:
//   String: class name
Value typeofNative(int argCount, Value* args) {
    if (argCount < 1) return OBJ_VAL(vm.nilClass->name);
    ObjClass* klass = getClassForValue(args[0]);

    if (klass != NULL) {
        return OBJ_VAL(klass->name);
    }

    return OBJ_VAL(copyString("UNKNOWN", 7));
}

//= chr
// Turns a number into a character
// Requires:
//   Integer: val
// Returns
//   String: string value
Value chrNative(int argCount, Value* args) {
    if (argCount != 1) {
        return NIL_VAL;
    }

    int64_t codePoint;

    if (IS_INT(args[0])) {
        codePoint = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        codePoint = (int64_t)AS_FLOAT(args[0]);
    } else {
        return NIL_VAL;
    }

    if (codePoint < 0 || codePoint > 255) {
        return NIL_VAL;
    }

    char c_str[2];
    c_str[0] = (char)(uint8_t)codePoint;
    c_str[1] = '\0';

    return OBJ_VAL(copyString(c_str, 1));
}

//= eval
// Evaluates a string as slox code.
// Requires:
//   String: str
Value evalNative(int argCount, Value* args) {
    if (argCount != 1) {
        ARG_ERROR("eval() expects exactly 1 argument, got %d.", argCount);
        return NIL_VAL;
    }

    if (!IS_STRING(args[0])) {
        TYPE_ERROR("Argument to eval() must be a string.");
        return NIL_VAL;
    }

    ObjString* source = AS_STRING(args[0]);

    ObjString* filename = copyString("<eval>", 6);
    push(OBJ_VAL(filename));
    ObjFunction* function = compile(source->chars, filename);
    pop();
    if (function == NULL) {
        return NIL_VAL;
    }

    push(OBJ_VAL(function));
    ObjClosure* closure = newClosure(function);
    pop();
    push(OBJ_VAL(closure));

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);
    VM_CALLBACK_ENTER(priorFrameCount);

    int priorTryCount = vm.tryCount;

    if (callValue(OBJ_VAL(closure), 0)) {
        if (vm.frameCount > priorFrameCount) {
            InterpretResult result = run();
            VM_CALLBACK_CHECK_ERROR(result, oldExitDepth, callbackStackStart, priorFrameCount);
        }

        if (vm.tryCount < priorTryCount) {
            VM_CALLBACK_EXIT(oldExitDepth);
            return NIL_VAL;
        }

        Value evalResult = pop();

        VM_CALLBACK_EXIT(oldExitDepth);
        return evalResult;
    }
    VM_CALLBACK_EXIT(oldExitDepth);
    return NIL_VAL;
}

//= create_instance
// Creates a new instance from a class name or class object, running init() when present.
// Requires:
//   String|Class: class
// Optional:
//   Value: arguments passed to init()
// Returns
//   Instance: instance of class
Value createInstanceNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("create_instance() requires at least a class name or class object.");
        return NIL_VAL;
    }

    // 1. resolve the class from either a string name or a direct class reference
    ObjClass* klass = NULL;
    if (IS_STRING(args[0])) {
        ObjString* className = AS_STRING(args[0]);
        Value classVal;
        // look up class in globals
        if (!GET_GLOBAL(className, &classVal) || !IS_CLASS(classVal)) {
            TYPE_ERROR("Class '%s' not found or is not a class.", className->chars);
            return NIL_VAL;
        }
        klass = AS_CLASS(classVal);
    } else if (IS_CLASS(args[0])) {
        klass = AS_CLASS(args[0]);
    } else {
        TYPE_ERROR("create_instance() first argument must be a string class name or a Class.");
        return NIL_VAL;
    }

    // 2. allocate the new instance
    ObjInstance* instance = newInstance(klass);
    push(OBJ_VAL(instance));

    // 3. check if the class defines an 'init' constructor method
    Value initializer;
    bool hasInit = tableGet(&klass->methods, vm.initString, &initializer);

    if (hasInit) {
        // prepare to call ini():
        // push the instance as 'this' (receiver for the method call)
        push(OBJ_VAL(instance));

        // push all remaining aruments (args[1] to args[argCount - 1]) onto the stack
        int callArgCount = argCount - 1;
        for (int i = 1; i < argCount; i++) {
            push(args[i]);
        }

        // init vm callback tracking
        VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);
        VM_CALLBACK_ENTER(priorFrameCount);
        int priorTryCount = vm.tryCount;

        // invoke the initializer method
        // the number of arguments passed to callValue is (argCount - 1)
        if (callValue(initializer, callArgCount)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult result = run();
                VM_CALLBACK_CHECK_ERROR(result, oldExitDepth, callbackStackStart, priorFrameCount);
            }

            if (vm.tryCount < priorTryCount) {
                VM_CALLBACK_EXIT(oldExitDepth);
                pop();
                return NIL_VAL;
            }

            pop();
        }
        VM_CALLBACK_EXIT(oldExitDepth);
    }

    Value created = pop();

    return created;
}

//= program(filename)
// Creates a new class based off the name of the file. Not totally working.
// Then an instance can be created with class_name().
// Requires:
//   String: filename
// Returns:
//   Class: class value
Value programNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "program() expects a string filename argument.");
        return NIL_VAL;
    }

    ObjString* filename = AS_STRING(args[0]);
    push(OBJ_VAL(filename));
    char* source = locateAndReadLoxFile(filename->chars);

    if (source == NULL) {
        LOAD_ERROR("Could not locate or read class file '%s'.", filename->chars);
        return NIL_VAL;
    }

    const char* pathStart = filename->chars;
    const char* lastSlash = strrchr(pathStart, '/');
    if (lastSlash != NULL) {
        pathStart = lastSlash + 1;
    }

    int nameLength = (int)strlen(pathStart);
    if (nameLength > 4 && strcmp(pathStart + nameLength - 4, ".lox") == 0) {
        nameLength -= 4;
    }

    char* sanitizedName = malloc(nameLength + 1);
    memcpy(sanitizedName, pathStart, nameLength);
    sanitizedName[nameLength] = '\0';

    for (int i = 0; i < nameLength; i++) {
        if (sanitizedName[i] == '-' || sanitizedName[i] == ' ' || sanitizedName[i] == '.') {
            sanitizedName[i] = '_';
        }
    }
    ObjString* className = copyString(sanitizedName, nameLength);
    free(sanitizedName);

    push(OBJ_VAL(className));

    ObjClass* klass = newClass(className);
    push(OBJ_VAL(klass));

    klass->superclass = vm.objectClass;
    bool success = compileClassModule(source, klass);
    free(source);

    pop();
    pop();

    if (!success) {
        LOAD_ERROR("Compile error inside dynamic class '%s'.", filename->chars);
        return NIL_VAL;
    }

    return OBJ_VAL(klass);
}

static inline Value getCheckTarget(int argCount, Value* args) {
    if (IS_NATIVE(args[-1])) {
        return (argCount > 0) ? args[0] : NIL_VAL;
    }
    return args[-1];
}

//= isfloat
// Checks if a value is a float.
// Requires:
//   Value: val
// Returns:
//   Bool: true if float

//@ Object
//: isfloat
// Checks if a value is a float
// Returns:
//   Bool: true if float
Value isFloatNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_FLOAT(target));
}

//= isnumber
// Checks if a value is a number (either float or integer).
// Requires:
//   Value: val
// Returns:
//   Bool: true if number
Value isNumberNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_FLOAT(target) || IS_INT(target));
}

//= isint
// Checks if a value is an integer.
// Requires:
//   Value: val
// Returns:
//   Bool: true if int
Value isIntNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_INT(target));
}

//= isstring
// Checks if a value is a string.
// Requires:
//   Value: val
// Returns:
//   Bool: true if string

//@ Object
//: isstring
// Checks if a value is a string
// Returns:
//   Bool: true if string
Value isStringNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_STRING(target));
}

//= isbool
// Checks if a value is a bool (boolean)
// Requires:
//   Value: val
// Returns:
//   Bool: true if bool

//@ Object
//: isbool
// Checks if a value is a bool
// Returns:
//   Bool: true if bool
Value isBoolNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_BOOL(target));
}

//= isnil
// Checks if a value is nil
// Requires:
//   Value: val
// Returns:
//   Bool: true if nil

//@ Object
//: isnil
// Checks if a value is nil
// Returns:
//   Bool: true if nil
Value isNilNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_NIL(target));
}

//= isclass
// Checks if a value is a class
// Requires:
//   Value: val
// Returns:
//   Bool: true if class

//@ Object
//: isclass
//  Checks if a value is a class
// Returns:
//   Bool: true if class
Value isClassNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_CLASS(target));
}

//= isinstance
// Checks if a value is an instance
// Requires:
//   Value: val
// Returns:
//   Bool: true if instance

//@ Object
//: isinstance
// Checks if a value is an instance
// Returns:
//   Bool: true if instance
Value isInstanceNative(int argCount, Value* args) {
    Value target = getCheckTarget(argCount, args);
    return BOOL_VAL(IS_INSTANCE(target));
}

//@ Array
// Array class type for native array type.
// An array can be created with Array(1, 2, 3)
// or [1, 2, 3].
// Arrays can also be filled and with a preset length
// using [0; 25].
// Arrays can be accessed with an index like a[5], both
// get and set. You can only access an index that already exists,
// otherwise it will cause an out of bounds error.  Arrays can be
// expanded using .push(), and the last item can be removed/retrieved
// with .pop().
// Optional:
//   Comma separated list of values
// Returns:
//   Array

ObjArray* collectMethodsForClass(ObjClass* targetClass, bool recurse) {
    ObjArray* list = newArray();
    push(OBJ_VAL(list));

    Table seen;
    initTable(&seen);

    ObjClass* current = targetClass;
    while (current != NULL) {
        Table* table = &current->methods;
        for (int i = 0; i < table->capacity; i++) {
            Entry* entry = &table->entries[i];
            if (entry->key != NULL) {
                Value dummy;
                if (!tableGet(&seen, entry->key, &dummy)) {
                    tableSet(&seen, entry->key, BOOL_VAL(true));
                    arrayAppend(list, OBJ_VAL(entry->key));
                }
            }
        }

        if (!recurse) break;
        current = current->superclass;

        if (current == NULL && targetClass != vm.objectClass && targetClass->superclass == NULL) {
            current = vm.objectClass;
        }
    }

    freeTable(&seen);
    return (ObjArray*)AS_OBJ(pop());
}

//@ Object
// Base class for all objects

//: list_fields
// Lists all fields of an object
// Returns:
//   Array
Value listFieldsNative(int argCount, Value* args) {
    GC_SCOPE;

    if (!IS_INSTANCE(args[-1])) {
        return OBJ_VAL(newArray());
    }

    ObjInstance* instance = AS_INSTANCE(args[-1]);

    ObjArray* array = newArray();
    pushTemp(OBJ_VAL(array));

    for (int i = 0; i < instance->fields.capacity; i++) {
        Entry* entry = &instance->fields.entries[i];
        if (entry->key != NULL) {
            arrayAppend(array, OBJ_VAL(entry->key));
        }
    }

    return OBJ_VAL(array);
}

//@ Object
//: get_field
// Get the value of a field of an object
// Requires:
//   String: key
// Returns:
//   Value: Value of field, or nil if wrong type of object or field doesn't exist
Value getFieldNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount == 1, "get_field() expects a string argument.");
        return NIL_VAL;
    }

    Value receiver = args[-1];
    ObjString* fieldName = AS_STRING(args[0]);
    Value value;

    if (IS_INSTANCE(receiver)) {
        if (tableGet(&AS_INSTANCE(receiver)->fields, fieldName, &value)) {
            return value;
        }
    } else if (IS_CLASS(receiver)) {
        if (tableGet(&AS_CLASS(receiver)->fields, fieldName, &value)) {
            return value;
        }
    } else {
        TYPE_ERROR("Only instance and classes can have fields.");
        return NIL_VAL;
    }

    return NIL_VAL;
}

//@ Object
//: set_field
// Set a field to a value
// Requires:
//   String: field
//   Value: val
Value setFieldNative(int argCount, Value* args) {
    if (argCount != 2 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount == 2, "set_field() expects string, value arguments.");
        return NIL_VAL;
    }

    Value receiver = args[-1];
    ObjString* fieldName = AS_STRING(args[0]);
    Value value = args[1];

    if (IS_OBJ(receiver)) {
        if (IS_INSTANCE(receiver)) {
            ObjInstance* instance = AS_INSTANCE(receiver);
            if (instance->obj.klass) {
                if (instance->obj.klass->name) {
                }
            }
        }
    }
    if (IS_INSTANCE(receiver)) {
        tableSet(&AS_INSTANCE(receiver)->fields, fieldName, value);
    } else if (IS_CLASS(receiver)) {
        tableSet(&AS_CLASS(receiver)->fields, fieldName, value);
    } else {
        TYPE_ERROR("Only instances and classes can have fields.");
        return NIL_VAL;
    }
    return value;
}

//@ Object
//: alias
// Alias a method name to another method
Value aliasNative(int argCount, Value* args) {
    ObjClass* targetKlass = IS_CLASS(args[-1])
        ? AS_CLASS(args[-1])
        : getClassForValue(args[-1]);

    if (argCount < 2 || !IS_STRING(args[0]) || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "alias() must have 2 string arguments.");
        return NIL_VAL;
    }

    ObjString* oldName = AS_STRING(args[0]);
    ObjString* newName = AS_STRING(args[1]);

    Value originalMethod;
    if (!findMethod(targetKlass, oldName, &originalMethod)) {
        runtimeError("Method '%s' not found on class '%s'.",
                oldName->chars, targetKlass->name->chars);
        return NIL_VAL;
    }

    tableSet(&targetKlass->methods, AS_STRING(args[1]), originalMethod);
    return NIL_VAL;
}

//@ Object
//: get_methods
// Get list of methods available on this object.
// Optional:
//   Bool: recurse
// Returns:
//   Array
Value getMethodsNative(int argCount, Value* args) {
    Value receiver = args[-1];

    bool recurse = true;
    if (argCount > 0) {
        if (!IS_BOOL(args[0])) {
            TYPE_ERROR("Recurse argument must be a boolean.");
            return NIL_VAL;
        }
        recurse = AS_BOOL(args[0]);
    }

    ObjClass* targetClass = NULL;
    if (IS_CLASS(receiver)) {
        targetClass = AS_CLASS(receiver);
    } else {
        targetClass = getClassForValue(receiver);
    }

    if (targetClass == NULL) {
        TYPE_ERROR("Cannot get methods of a non-object/non-class.");
        return NIL_VAL;
    }

    /*
    ObjArray* list = newArray();
    push(OBJ_VAL(list));

    Table seen;
    initTable(&seen);

    ObjClass* current = targetClass;
    while (current != NULL) {
        Table* table = &current->methods;
        for (int i = 0; i < table->capacity; i++) {
            Entry* entry = &table->entries[i];
            if (entry->key != NULL) {
                Value dummy;
                if (!tableGet(&seen, entry->key, &dummy)) {
                    tableSet(&seen, entry->key, BOOL_VAL(true));
                    arrayAppend(list, OBJ_VAL(entry->key));
                }
            }
        }

        if (!recurse) break;
        current = current->superclass;
    }

    freeTable(&seen);
    return pop();
    */
    ObjArray* methods = collectMethodsForClass(targetClass, recurse);
    return OBJ_VAL(methods);
}

//@ Object
//: has_method
// Check whether this object has a method.
// Alias: responds_to
// Requires:
//   String: method
// Returns:
//   Bool
Value hasMethodNative(int argCount, Value* args) {
    if (argCount != 1) {
        ARG_ERROR("has_method() expects exactly 1 argument.");
        return BOOL_VAL(false);
    }

    if (!IS_STRING(args[0])) {
        TYPE_ERROR("has_method() expects a string argument.");
        return BOOL_VAL(false);
    }

    Value receiver = args[-1];
    ObjString* methodName = AS_STRING(args[0]);

    ObjClass* klass = getClassForValue(receiver);
    if (klass == NULL) {
        return BOOL_VAL(false);
    }

    ObjClass* current = klass;
    Value method;

    while (current != NULL) {
        if (tableGet(&current->methods, methodName, &method)) {
            return BOOL_VAL(true);
        }
        current = current->superclass;
    }
    return BOOL_VAL(false);
}

//@ Object
//: superclass
// Get the superclass of this object. For a class receiver, returns that
// class's superclass; Object has no superclass and returns nil.
// Alias: get_superclass
// Returns:
//   Class
Value getSuperclassNative(int argCount, Value* args) {
    Value receiver = args[-1];
    ObjClass* klass = IS_CLASS(receiver)
        ? AS_CLASS(receiver)
        : getClassForValue(receiver);

    if (klass == NULL) {
        TYPE_ERROR("Cannot get superclass of a non-object type.");
        return NIL_VAL;
    }

    if (klass->superclass != NULL) {
        return OBJ_VAL(klass->superclass);
    }

    return NIL_VAL;
}

//@ Object
//: to_string
// Returns a string representation of this object
// Returns:
//   String
Value objectToStringNative(int argCount, Value* args) {
    //if (argCount != 0) return NIL_VAL;
    ObjInstance* instance = AS_INSTANCE(args[-1]);
    ObjString* name = instance->obj.klass->name;

    if (name->length > INT_MAX - 11) return NIL_VAL;

    int length = name->length + 11;
    char* buffer = ALLOCATE(char, (size_t)length + 1);

    buffer[0] = '<';
    memcpy(buffer + 1, name->chars, (size_t)name->length);
    memcpy(buffer + 1 + name->length, " instance>", 11);

    return OBJ_VAL(takeString(buffer, length));
}

//@ Object
//: class
// Get the class of this object. For a class receiver, returns its metaclass.
// Returns:
//   Class
Value objectClassMethod(int argCount, Value* args) {
    if (argCount != 0) {
        ARG_ERROR("Expected 0 arguments but got %d.", argCount);
        return NIL_VAL;
    }

    Value receiver = args[-1];
    ObjClass* klass = IS_CLASS(receiver)
        ? AS_CLASS(receiver)->obj.klass
        : getClassForValue(receiver);

    if (klass == NULL) {
        return NIL_VAL;
    }

    return OBJ_VAL(klass);
}

//@ Object
//: class_name
// Get the class of this object as a String. Shortcut for String(x.class())
// Returns:
//   String
Value objectClassNameMethod(int argCount, Value* args) {
    Value receiver = args[-1];
    ObjClass* klass = IS_CLASS(receiver)
        ? AS_CLASS(receiver)->obj.klass
        : getClassForValue(receiver);

    if (klass == NULL) {
        return NIL_VAL;
    }

    return OBJ_VAL(klass->name);
}

//@ Object
//: hash_key
// Returns the value's hash as a non-negative integer. Arrays, Maps and Sets
// are hashed by contents, so structurally equal containers share a hash.
// Other values use identity (or string content) hashing.
// Returns:
//   Integer
Value hashKeyNative(int argCount, Value* args) {
    (void)argCount;
    return INT_VAL((int64_t)hashValue(args[-1]));
}

//@ Object
//: is_same_as
// Returns true if the receiver and argument are the same object. Unlike ==,
// containers are not compared by contents. Scalars compare by type and value.
// Requires:
//   Value: other
// Returns:
//   Bool
Value objectIsSameAsNative(int argCount, Value* args) {
    if (argCount != 1) {
        ARG_ERROR("is_same_as() expects exactly 1 argument.");
        return NIL_VAL;
    }

    return BOOL_VAL(valuesEqualIdentity(args[-1], args[0]));
}

//@ Object
//: freeze
// Freeze an object so it can't be modified
// Returns:
//   Instance
Value objectFreezeNative(int argCount, Value* args) {
    Value receiver = args[-1];

    if (IS_CLASS(receiver)) {
        AS_CLASS(receiver)->isFrozen = true;
    } else if (IS_INSTANCE(receiver)) {
        AS_INSTANCE(receiver)->isFrozen = true;
    } else {
        TYPE_ERROR("Method .freeze() can only be called on classes or instances .");
        return NIL_VAL;
    }

    return receiver;
}

//@ Object
//: is_frozen
// Check if an object is frozen
// Returns:
//   Bool
Value objectIsfrozenNative(int argCount, Value* args) {
    Value receiver = args[-1];

    if (IS_CLASS(receiver)) {
        return BOOL_VAL(AS_CLASS(receiver)->isFrozen);
    } else if (IS_INSTANCE(receiver)) {
        return BOOL_VAL(AS_INSTANCE(receiver)->isFrozen);
    }
    TYPE_ERROR("Method .is_frozen() can only be called on classes or instances .");
    return NIL_VAL;
}

//= require()
// Load/require lox code from a file
// Requires:
//   String: filename
// Optional:
//   Bool: true if overwrite cache
// Return:
//   Bool: true if successful
Value requireNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "require() expects a file path string.");
        return NIL_VAL;
    }

    ObjString* path = AS_STRING(args[0]);

    bool reload = false;
    if (argCount >= 2) {
        if (!IS_BOOL(args[1])) {
            TYPE_ERROR("Second argument to require() must be a boolean.");
            return NIL_VAL;
        }
        reload = AS_BOOL(args[1]);
    }

    Value cachedRequire;
    if (!reload && tableGet(&vm.requires, path, &cachedRequire)) {
        return cachedRequire;
    }

    char* source = locateAndReadLoxFile(path->chars);
    if (source == NULL) {
        LOAD_ERROR("Could not open file '%s'.", path->chars);
        return NIL_VAL;
    }

    ObjString* nameKey = copyString("__name__", 8);
    push(OBJ_VAL(nameKey));

    Value oldName = NIL_VAL;
    tableGet(&vm.globals, nameKey, &oldName);
    push(oldName);

    tableSet(&vm.globals, nameKey, OBJ_VAL(path));

    ObjFunction* function = compile(source, path);
    free(source);

    if (function == NULL) {
        tableSet(&vm.globals, nameKey, oldName);
        pop();
        pop();
        return NIL_VAL;
    }

    push(OBJ_VAL(function));
    ObjClosure* closure = newClosure(function);

    vm.stackTop[-1] = OBJ_VAL(closure);

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);
    VM_CALLBACK_ENTER(priorFrameCount);

    if (callValue(OBJ_VAL(closure), 0)) {
        if (vm.frameCount > priorFrameCount) {
            InterpretResult result = run();
            if (result == INTERPRET_RUNTIME_ERROR || vm.exceptionThrown) {
                // Restore the module name before the callback error escapes.
                tableSet(&vm.globals, nameKey, oldName);
                VM_CALLBACK_CHECK_ERROR(result, oldExitDepth, callbackStackStart, priorFrameCount);
            }
        }

        Value exportResult = pop();

        if (IS_NIL(exportResult)) {
            exportResult = BOOL_VAL(true);
        }

        push(exportResult);
        tableSet(&vm.requires, path, exportResult);
        pop();

        tableSet(&vm.globals, nameKey, oldName);
        pop();
        pop();

        VM_CALLBACK_EXIT(oldExitDepth);
        return exportResult;
    }

    tableSet(&vm.globals, nameKey, oldName);
    pop();

    pop();
    pop();

    VM_CALLBACK_EXIT(oldExitDepth);
    return NIL_VAL;
}

//= inspect
// Get list of classes, methods, and fields on this instance/class
// Requires:
//   Value: object
Value inspectNative(int argCount, Value* args) {
    Value receiver = args[-1];

    ObjClass* targetClass = NULL;
    ObjInstance* instance = NULL;

    if (IS_INSTANCE(receiver)) {
        instance = AS_INSTANCE(receiver);
        targetClass = instance->obj.klass;
    } else if (IS_CLASS(receiver)) {
        targetClass = AS_CLASS(receiver);
    } else {
        targetClass = getClassForValue(receiver);
    }

    if (targetClass == NULL) {
        TYPE_ERROR("Cannot inspect non-object/non-class.");
        return NIL_VAL;
    }

    // main hierarchy array [0, 1, 2, ...]
    ObjArray* hierarchyArray = newArray();
    push(OBJ_VAL(hierarchyArray));

    ObjClass* current = targetClass;
    bool isFirst = true;

    while (current != NULL) {
        // map for this specific class tier
        ObjMap* levelMap = newMap();
        push(OBJ_VAL(levelMap));

        // 1. add the class name to the mape
        if (current->name != NULL) {
            mapSetByCStr(levelMap, "name", OBJ_VAL(current->name));
        }

        // 2. get methods for this specific class level only (recurse = false)
        ObjArray* methodsArray = collectMethodsForClass(current, false);
        mapSetByCStr(levelMap, "methods", OBJ_VAL(methodsArray));

        // 3. get fields only for the instance at index [0]
        if (isFirst && instance != NULL) {
            ObjArray* fieldsArray = newArray();
            push(OBJ_VAL(fieldsArray));

            for (int i = 0; i < instance->fields.capacity; i++) {
                Entry* entry = &instance->fields.entries[i];
                if (entry->key != NULL) {
                    arrayAppend(fieldsArray, OBJ_VAL(entry->key));
                }
            }
            mapSetByCStr(levelMap, "fields", OBJ_VAL(fieldsArray));
            pop();
        }

        arrayAppend(hierarchyArray, OBJ_VAL(levelMap));
        pop();

        isFirst = false;
        current = current->superclass;

        if (current == NULL && targetClass != vm.objectClass && targetClass->superclass == NULL) {
            current = vm.objectClass;
        }
    }

    return pop();
}

#define CORE_GLOBAL_LIST(X) \
    X("clock", clockNative) \
    X("str", strNative) \
    X("typeof", typeofNative) \
    X("chr", chrNative) \
    X("eval", evalNative) \
    X("create_instance", createInstanceNative) \
    X("program", programNative) \
    X("require", requireNative)

#define CORE_DUAL_LIST(X) \
    X("isnumber", isNumberNative) \
    X("isstring", isStringNative) \
    X("isbool", isBoolNative) \
    X("isnil", isNilNative) \
    X("isclass", isClassNative) \
    X("isinstance", isInstanceNative)

#define OBJECT_METHOD_LIST(X) \
    X("fields", listFieldsNative) \
    X("get_fields", listFieldsNative) \
    X("get_field", getFieldNative) \
    X("set_field", setFieldNative) \
    X("get_methods", getMethodsNative) \
    X("inspect", inspectNative) \
    X("alias", aliasNative) \
    X("has_method", hasMethodNative) \
    X("responds_to", hasMethodNative) \
    X("get_superclass", getSuperclassNative) \
    X("superclass", getSuperclassNative) \
    X("to_string", objectToStringNative) \
    X("class", objectClassMethod) \
    X("class_name", objectClassNameMethod) \
    X("hash_key", hashKeyNative) \
    X("is_same_as", objectIsSameAsNative) \
    X("freeze", objectFreezeNative) \
    X("is_frozen", objectIsfrozenNative)

void initCoreLibrary() {
#define X(name, func) defineNative(name, func);
    CORE_GLOBAL_LIST(X)
#undef X

#define X(name, func) \
    defineNative(name, func); \
    defineNativeMethod(vm.objectClass, name, func);
    CORE_DUAL_LIST(X)
#undef X

#define X(name, func) defineNativeMethod(vm.objectClass, name, func);
    OBJECT_METHOD_LIST(X)
#undef X
}

#define STRING_METHOD_LIST(X) \
    X("trim", stringTrimNative) \
    X("contains", stringContainsNative) \
    X("starts_with", stringStartsWithNative) \
    X("ends_with", stringEndsWithNative) \
    X("find", stringFindNative) \
    X("rfind", stringRfindNative) \
    X("to_upper", stringToUpperNative) \
    X("to_lower", stringToLowerNative) \
    X("len", stringLenNative) \
    X("length", stringLenNative) \
    X("length_utf8", stringLenUTF8Native) \
    X("split", stringSplitNative) \
    X("slice", stringSliceNative) \
    X("substring", stringSliceNative) \
    X("to_array", stringToarrayNative) \
    X("to_float", toFloatNative) \
    X("tokens", stringTokensNative) \
    X("pad_center", stringPadCenterNative) \
    X("pad_right", stringPadRightNative) \
    X("pad_left", stringPadLeftNative) \
    X("format", stringFormatNative) \
    X("parse", mathParseNative) \
    X("from_hex", fromHexNative) \
    X("from_bin", fromBinNative) \
    X("replace", stringReplaceNative) \
    X("tr", stringTrNative)

//@ String
//: trim
// Trims whitespace from beginning and end of string
// Returns:
//   String: new string
Value stringTrimNative(int argCount, Value* args) {
    ObjString* str = AS_STRING(args[-1]);
    char* start = str->chars;
    char* end = str->chars + str->length - 1;

    while (isspace(*start)) start++;

    while (end > start && isspace(*end)) end--;

    int newLength = (int)(end - start + 1);
    if (newLength <= 0) return OBJ_VAL(copyString("", 0));

    return OBJ_VAL(copyString(start, newLength));
}

//@ String
//: contains
// Checks if a string contains another string.
// If actual position is needed, use find().
// Requires:
//   String: needle
// Returns:
//   Bool: true if it does
Value stringContainsNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        return BOOL_VAL(false);
    }

    ObjString* haystack = AS_STRING(args[-1]);
    ObjString* needle = AS_STRING(args[0]);

    return BOOL_VAL(memmem(haystack->chars, haystack->length,
                           needle->chars, needle->length) != NULL);
}

//@ String
//: starts_with
// Checks if a string starts with another string.
// An empty prefix always matches.
// Requires:
//   String: prefix
// Returns:
//   Bool: true if it does
Value stringStartsWithNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        return BOOL_VAL(false);
    }

    ObjString* string = AS_STRING(args[-1]);
    ObjString* prefix = AS_STRING(args[0]);

    if (prefix->length > string->length) {
        return BOOL_VAL(false);
    }

    return BOOL_VAL(memcmp(string->chars, prefix->chars,
                           (size_t)prefix->length) == 0);
}

//@ String
//: ends_with
// Checks if a string ends with another string.
// An empty suffix always matches.
// Requires:
//   String: suffix
// Returns:
//   Bool: true if it does
Value stringEndsWithNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        return BOOL_VAL(false);
    }

    ObjString* string = AS_STRING(args[-1]);
    ObjString* suffix = AS_STRING(args[0]);

    if (suffix->length > string->length) {
        return BOOL_VAL(false);
    }

    return BOOL_VAL(memcmp(string->chars + string->length - suffix->length,
                           suffix->chars, (size_t)suffix->length) == 0);
}

//@ String
//: find
// Checks if a string contains another string, or a character.
// Requires:
//   String or Integer: needle
// Returns:
//   Integer: index of first position of string
Value stringFindNative(int argCount, Value* args) {
    if (argCount != 1 || (!IS_STRING(args[0]) && !IS_INT(args[0]))) {
        return NIL_VAL;
    }

    ObjString* haystack = AS_STRING(args[-1]);
    
    if (IS_INT(args[0])) {
        int64_t targetByte = AS_INT(args[0]);
        if (targetByte < 0 || targetByte > 255) return INT_VAL(-1);
        char* match = (char*)memchr(haystack->chars, (int)targetByte, haystack->length);
        return match ? INT_VAL((int)(match - haystack->chars)) : INT_VAL(-1);
    }

    if (IS_STRING(args[0])) {
        ObjString* needle = AS_STRING(args[0]);
        char* location = memmem(haystack->chars, haystack->length,
                                needle->chars, needle->length);
        if (location != NULL) {
            return INT_VAL(location - haystack->chars);
        }
        return INT_VAL(-1);
    }
    return INT_VAL(-1);
}

//@ String
//: rfind
// Checks if a string contains another string, searching from max index, default end
// Requires:
//   String or Integer: needle
// Optional:
//   Integer: index
// Returns:
//   Integer: index of last position in string
Value stringRfindNative(int argCount, Value* args) {
    ObjString* haystack = AS_STRING(args[-1]);

    if (argCount < 1) {
        ARG_ERROR("rfind() requiress a string to search for.");
        return NIL_VAL;
    }

    int hLen = haystack->length;
    const char* hStr = haystack->chars;

    int64_t maxIdx = hLen - 1;
    if (argCount >= 2 && IS_INT(args[1])) {
        int64_t customIdx = AS_INT(args[1]);
        if (customIdx < maxIdx) maxIdx = customIdx;
    }

    if (maxIdx < 0 || hLen == 0) return INT_VAL(-1);

    int64_t targetByte = -1;

    if (IS_INT(args[0])) {
        targetByte = AS_INT(args[0]);
        if (targetByte < 0 || targetByte > 255) return INT_VAL(-1);
        char* match = (char*)memrchr(hStr, (int)targetByte, (size_t)maxIdx + 1);
        return match ? INT_VAL((int)(match - hStr)) : INT_VAL(-1);
    }

    if (IS_STRING(args[0])) {
        ObjString* needle = AS_STRING(args[0]);
        int nLen = needle->length;
        const char* nStr = needle->chars;

        if (nLen == 1) {
            targetByte = (unsigned char)nStr[0];
            char* match = (char*)memrchr(hStr, (int)targetByte, (size_t)maxIdx + 1);
            return match ? INT_VAL((int)(match - hStr)) : INT_VAL(-1);
        }

        if (nLen == 0) return INT_VAL(maxIdx);
        if (nLen > hLen) return INT_VAL(-1);

        int start = (int)maxIdx;
        if (start + nLen > hLen) {
            start = hLen - nLen;
        }

        for (int i = start; i >= 0; i--) {
            if (memcmp(hStr + i, nStr, nLen) == 0) {
                return INT_VAL(i);
            }
        }
        return INT_VAL(-1);
    }
    return NIL_VAL;
}

//@ String
//: to_upper
// Convert string to upper case.
// Returns:
//   String: new string converted to upper case
Value stringToUpperNative(int argCount, Value* args) {
    ObjString* str = AS_STRING(args[-1]);

    char* buffer = ALLOCATE(char, (size_t)str->length + 1);
    if (buffer == NULL) {
        runtimeError("to_upper() failed to allocate memory.");
        return NIL_VAL;
    }

    for (int i = 0; i < str->length; i++) {
        buffer[i] = toupper((unsigned char)str->chars[i]);
    }
    buffer[str->length] = '\0';

    return OBJ_VAL(takeString(buffer, str->length));
}

//@ String
//: to_lower
// Convert string to lower case.
// Returns:
//   String: new string converted to lower case
Value stringToLowerNative(int argCount, Value* args) {
    ObjString* str = AS_STRING(args[-1]);

    char* buffer = ALLOCATE(char, (size_t)str->length + 1);
    if (buffer == NULL) {
        runtimeError("to_lower() failed to allocate memory.");
        return NIL_VAL;
    }

    for (int i = 0; i < str->length; i++) {
        buffer[i] = tolower((unsigned char)str->chars[i]);
    }
    buffer[str->length] = '\0';

    return OBJ_VAL(takeString(buffer, str->length));
}

//@ String
//: length
// Get length of string.
// Aliases: len
// Returns:
//   Integer: length of string
Value stringLenNative(int argCount, Value* args) {
    ObjString* str = AS_STRING(args[-1]);
    return INT_VAL((double)str->length);
}

int count_utf8_codepoints(const char* s, int byte_len) {
    int count = 0;
    for (int i = 0; i < byte_len; i++) {
        if ((s[i] & 0xc0) != 0x80) {
            count++;
        }
    }
    return count;
}

//@ String
//: length_utf8
// Get length of utf8 string.
// If is plain ascii, will be the same as .length().
// Returns:
//   Integer: length of string
Value stringLenUTF8Native(int argCount, Value* args) {
    ObjString* str = AS_STRING(args[-1]);

    if (str->utf8Length != -1) {
        return INT_VAL(str->utf8Length);
    }

    str->utf8Length = count_utf8_codepoints(str->chars, str->length);
    return INT_VAL(str->utf8Length);
}

//@ String
//: split
// Split a string by another string, splitting by "" splits into characters
// Requires:
//   String: sep
// Returns:
//   Array
Value stringSplitNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("split() expects 1 argument.");
        return NIL_VAL;
    }

    Value val = args[0];
    ObjString* receiver = AS_STRING(args[-1]);

    if (IS_STRING(val)) {
        ObjString* sep = AS_STRING(args[0]);

        ObjArray* result = newArray();
        push(OBJ_VAL(result));

        if (sep->length == 0) {
            for (int i = 0; i < receiver->length; i++) {
                ObjString* charStr = copyString(receiver->chars + i, 1);
                push(OBJ_VAL(charStr));
                arrayAppend(result, OBJ_VAL(charStr));
                pop();
            }
            return pop();
        }

        char* text = receiver->chars;
        char* end = receiver->chars + receiver->length;
        char* found;
        int sepLen = sep->length;

        while (text <= end && (found = memmem(text, end - text, sep->chars, sepLen)) != NULL) {
            int segmentLen = (int)(found - text);

            ObjString* segment = copyString(text, segmentLen);
            push(OBJ_VAL(segment));
            arrayAppend(result, OBJ_VAL(segment));
            pop();

            text = found + sepLen;
        }

        ObjString* lastSegment = copyString(text, (int)(end - text));
        push(OBJ_VAL(lastSegment));
        arrayAppend(result, OBJ_VAL(lastSegment));
        pop();

        return pop();
    } else if (IS_INT(val) || (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val)))) {
        int64_t raw_size = IS_INT(val) ? AS_INT(val) : (int64_t)AS_FLOAT(val);


        if (raw_size <= 0) {
            runtimeError("split size must be > 0.");
            return NIL_VAL;
        }

        if (raw_size > INT_MAX) {
            runtimeError("split size exceeds maximum string limit.");
            return NIL_VAL;
        }

        int split_size = (int)raw_size;
        ObjArray* array = newArray();
        push(OBJ_VAL(array));

        int index = 0;

        while (index < receiver->length) {
            int rem = receiver->length - index;
            int current_size = (rem < split_size) ? rem : split_size;

            ObjString* str = copyString(&receiver->chars[index], current_size);
            push(OBJ_VAL(str));
            arrayAppend(array, OBJ_VAL(str));
            pop();

            index += split_size;
        }
        return pop();
    }
    TYPE_ERROR("split() expects a string or positive number arguments.");
    return NIL_VAL;
}

//@ String
//: slice
// Get a slice (or substring) of a string. First parameter is start index,
// second optional parameter is end index, or end of string.
// Can use negative numbers to start from end of string, so str.slice(-4, -2) would be
// slice from 4 characters from end of string to 2 characters from end of string.
// Requires:
//   Value: start
// Optional:
//   Value: end
// Returns:
//   String: section of string
Value stringSliceNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("slice() expects at least a start index.");
        return NIL_VAL;
    }

    int64_t rawStart;
    if (IS_INT(args[0])) {
        rawStart = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        rawStart = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("slice() start index must be an integer.");
        return NIL_VAL;
    }

    ObjString* dom = AS_STRING(args[-1]);
    int64_t length = dom->length;

    // Keep indices in 64-bit through clamping. Casting to int first would wrap
    // large values into unrelated in-range indices.
    int64_t start = rawStart;
    if (start < 0) start += length;
    if (start < 0) start = 0;
    if (start > length) start = length;

    int64_t end = length;
    if (argCount >= 2 && !IS_NIL(args[1])) {
        int64_t rawEnd;
        if (IS_INT(args[1])) {
            rawEnd = AS_INT(args[1]);
        } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
            rawEnd = (int64_t)AS_FLOAT(args[1]);
        } else {
            TYPE_ERROR("slice() end index must be an integer.");
            return NIL_VAL;
        }

        end = rawEnd;
        if (end < 0) end += length;
        if (end < 0) end = 0;
        if (end > length) end = length;
    }

    if (start >= end) return OBJ_VAL(copyString("", 0));

    return OBJ_VAL(copyString(dom->chars + (int)start, (int)(end - start)));
}

//@ String
//: to_array
// Convert string to array of integers, ascii values of characters.
// Returns:
//   Array
Value stringToarrayNative(int argCount, Value* args) {
    ObjString* string = AS_STRING(args[-1]);
    ObjArray* array = newArray();
    push(OBJ_VAL(array));

    for (int i = 0; i < string->length; i++) {
        uint8_t byte = (uint8_t)string->chars[i];
        arrayAppend(array, INT_VAL(byte));
    }

    return pop();
}

//@ String
//: tokens
// Splits a string on whitespace. 
// Only splits on whitespace, not on different character types. "function(" would be one token still.
// Returns:
//   Array
Value stringTokensNative(int argCount, Value* args) {
    if (argCount > 0) {
        ARG_ERROR("tokens() expects 0 arguments.");
        return NIL_VAL;
    }

    ObjString* receiver = AS_STRING(args[-1]);

    ObjArray* result = newArray();
    push(OBJ_VAL(result));

    char* chars = receiver->chars;
    int length = receiver->length;
    int i = 0;

    while (i < length) {
        while (i < length && isspace((unsigned char)chars[i])) {
            i++;
        }

        if (i >= length) break;

        int start = i;

        while (i < length && !isspace((unsigned char)chars[i])) {
            i++;
        }
        int tokenLen = i - start;

        ObjString* token = copyString(chars + start, tokenLen);
        push(OBJ_VAL(token));
        arrayAppend(result, OBJ_VAL(token));
        pop();
    }
    return pop();
}

//@ String
//: pad_center
// Pad a string to a specific size with a pad character, default space
// Requires:
//   Value: width
//   String: fillchar
Value stringPadCenterNative(int argCount, Value* args) {
    if (argCount < 2 || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "pad_center() expects a width integer and a 1-character pad string.");
        return NIL_VAL;
    }

    int64_t rawWidth;
    if (IS_INT(args[0])) {
        rawWidth = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        rawWidth = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("pad_center() width must be an integer.");
        return NIL_VAL;
    }

    ObjString* str = AS_STRING(args[-1]);

    if (rawWidth <= str->length) return args[-1];

    if (rawWidth > INT_MAX - 1) {
        runtimeError("pad_center() width is too large.");
        return NIL_VAL;
    }

    int width = (int)rawWidth;

    ObjString* padStr = AS_STRING(args[1]);
    if (padStr->length == 0) {
        runtimeError("pad_center() pad string cannot be empty.");
        return NIL_VAL;
    }

    char fill = padStr->chars[0];

    int totalPad = width - str->length;
    int leftPad = totalPad / 2;
    int rightPad = totalPad - leftPad;

    char* buffer = ALLOCATE(char, width + 1);
    memset(buffer, fill, leftPad);
    memcpy(buffer + leftPad, str->chars, str->length);
    memset(buffer + leftPad + str->length, fill, rightPad);
    buffer[width] = '\0';

    return OBJ_VAL(takeString(buffer, width));
}

//@ String
//: pad_right
// Pad a string to a specific size with a pad character, default space
// Requires:
//   Value: width
//   String: fillchar
Value stringPadRightNative(int argCount, Value* args) {
    if (argCount < 2 || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "pad_right() expects a number and a 1-character pad string.");
        return NIL_VAL;
    }

    int64_t rawWidth;
    if (IS_INT(args[0])) {
        rawWidth = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        rawWidth = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("pad_right() width must be an integer.");
        return NIL_VAL;
    }

    ObjString* str = AS_STRING(args[-1]);

    if (rawWidth <= str->length) return args[-1];

    if (rawWidth > INT_MAX - 1) {
        runtimeError("pad_right() width is too large.");
        return NIL_VAL;
    }

    int width = (int)rawWidth;

    ObjString* padStr = AS_STRING(args[1]);
    if (padStr->length == 0) {
        runtimeError("pad_right() pad string cannot be empty.");
        return NIL_VAL;
    }

    char fill = padStr->chars[0];
    int padLen = width - str->length;

    char* buffer = ALLOCATE(char, width + 1);
    memcpy(buffer, str->chars, str->length);
    memset(buffer + str->length, fill, padLen);
    buffer[width] = '\0';

    return OBJ_VAL(takeString(buffer, width));
}

//@ String
//: pad_left
// Pad a string to a specific size with a pad character, default space
// Requires:
//   Value: width
//   String: fillchar
Value stringPadLeftNative(int argCount, Value* args) {
    if (argCount < 2 || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "pad_left() expects a number and a 1-character pad string.");
        return NIL_VAL;
    }

    int64_t rawWidth;
    if (IS_INT(args[0])) {
        rawWidth = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        rawWidth = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("pad_left() width must be an integer.");
        return NIL_VAL;
    }

    ObjString* str = AS_STRING(args[-1]);

    if (rawWidth <= str->length) return args[-1];

    if (rawWidth > INT_MAX - 1) {
        runtimeError("pad_left() width is too large.");
        return NIL_VAL;
    }

    int width = (int)rawWidth;

    ObjString* padStr = AS_STRING(args[1]);
    if (padStr->length == 0) {
        runtimeError("pad_left() pad string cannot be empty.");
        return NIL_VAL;
    }

    char fill = padStr->chars[0];
    int padLen = width - str->length;

    char* buffer = ALLOCATE(char, width + 1);
    memset(buffer, fill, padLen);
    memcpy(buffer + padLen, str->chars, str->length);
    buffer[width] = '\0';

    return OBJ_VAL(takeString(buffer, width));
}

static void appendFormatted(char** buffer, int* length, int* capacity,
                            const char* spec, ...) {
    va_list args;
    va_start(args, spec);
    va_list argsCopy;
    va_copy(argsCopy, args);
    int needed = vsnprintf(NULL, 0, spec, args);
    va_end(args);

    if (needed < 0) {
        va_end(argsCopy);
        return;
    }

    int64_t required = (int64_t)*length + (int64_t)needed + 1;
    if (required > INT_MAX) {
        va_end(argsCopy);
        return;
    }

    if (required > *capacity) {
        int oldCapacity = *capacity;
        while ((int64_t)*capacity < required) {
            if (*capacity > INT_MAX / 2) {
                *capacity = INT_MAX;
                break;
            }
            *capacity *= 2;
        }
        *buffer = GROW_ARRAY(char, *buffer, oldCapacity, *capacity);
    }

    vsnprintf(*buffer + *length, (size_t)needed + 1, spec, argsCopy);
    va_end(argsCopy);
    *length += needed;
}

//@ String
//: format
// Get a string format similar to printf(). Format string recognizes s, d, f, b, for string, int/float, and bool.
// Requires:
//   String: format
//   Args: args
Value stringFormatNative(int argCount, Value* args) {
    ObjString* formatStr = AS_STRING(args[-1]);

    int capacity = formatStr->length + 64;
    char* buffer = ALLOCATE(char, capacity);
    int length = 0;
    int currentArg = 0;

    for (int i = 0; i < formatStr->length; i++) {
        if (length + 32 > capacity) {
            int oldCapacity = capacity;
            while (length + 32 > capacity) capacity *= 2;
            buffer = GROW_ARRAY(char, buffer, oldCapacity, capacity);
        }

        if (formatStr->chars[i] == '%' && i + 1 < formatStr->length) {
            int specStart = i;
            i++;

            if (formatStr->chars[i] == '%') {
                buffer[length++] = '%';
                continue;
            }

            // 1. parse optional flags: '-' '+' '0' ' '
            while (i < formatStr->length &&
                (formatStr->chars[i] == '-' || formatStr->chars[i] == '+' ||
                 formatStr->chars[i] == '0' || formatStr->chars[i] == ' ')) {
                i++;
            }

            // 2. parse optional width (eg 20 in %20s)
            while (i < formatStr->length && isdigit((unsigned char)formatStr->chars[i])) {
                i++;
            }

            // 3. parse optional precision (eg .2 in %.2f)
            if (i < formatStr->length && formatStr->chars[i] == '.') {
                i++;
                while (i < formatStr->length && isdigit((unsigned char)formatStr->chars[i])) {
                    i++;
                }
            }

            // incomplete specifier at end of string: output remaining characters
            if (i >= formatStr->length) {
                int remaining = formatStr->length - specStart;

                if (length + remaining + 1 > capacity) {
                    int oldCapacity = capacity;
                    while (length + remaining + 1 > capacity) capacity *= 2;
                    buffer = GROW_ARRAY(char, buffer, oldCapacity, capacity);
                }

                memcpy(buffer + length, formatStr->chars + specStart, (size_t)remaining);
                length += remaining;
                break;
            }

            char specifier = formatStr->chars[i];

            // extract the full specifier string (eg "%-20s", "%10.2f")
            int specLen = i - specStart + 1;
            char* specBuf = ALLOCATE(char, (size_t)specLen + 1);
            memcpy(specBuf, formatStr->chars + specStart, specLen);
            specBuf[specLen] = '\0';

            // missing arguments: write the specifier literally
            if (currentArg >= argCount) {
                appendFormatted(&buffer, &length, &capacity, "%s", specBuf);
                FREE_ARRAY(char, specBuf, specLen + 1);
                continue;
            }

            Value val = args[currentArg++];

            // string specifier variant for fallback types (eg convert %-10d to %-10s for nan)
            char* stringSpecBuf = ALLOCATE(char, (size_t)specLen + 1);
            memcpy(stringSpecBuf, specBuf, specLen + 1);
            stringSpecBuf[specLen - 1] = 's';

            switch (specifier) {
                case 's':
                    {
                        const char* strVal = "<object>";
                        if (IS_STRING(val)) {
                            strVal = AS_STRING(val)->chars;
                        } else if (IS_NIL(val)) {
                            strVal = "nil";
                        }
                        appendFormatted(&buffer, &length, &capacity, specBuf, strVal);
                    }
                    break;
                case 'd':
                case 'i':
                case 'x':
                case 'X':
                    {
                        if (IS_INT(val)) {
                            char* intSpecBuf = ALLOCATE(char, (size_t)specLen + 3);
                            memcpy(intSpecBuf, specBuf, specLen - 1);
                            intSpecBuf[specLen - 1] = 'l';
                            intSpecBuf[specLen] = 'l';
                            intSpecBuf[specLen + 1] = specifier;
                            intSpecBuf[specLen + 2] = '\0';

                            if (specifier == 'x' || specifier == 'X') {
                                appendFormatted(&buffer, &length, &capacity, intSpecBuf,
                                                (unsigned long long)AS_INT(val));
                            } else {
                                appendFormatted(&buffer, &length, &capacity, intSpecBuf,
                                                (long long)AS_INT(val));
                            }
                            FREE_ARRAY(char, intSpecBuf, specLen + 3);
                        } else {
                            appendFormatted(&buffer, &length, &capacity, stringSpecBuf, "NaN");
                        }
                    }
                    break;
                case 'f':
                    {
                        if (IS_FLOAT(val)) {
                            appendFormatted(&buffer, &length, &capacity, specBuf, AS_FLOAT(val));
                        } else {
                            appendFormatted(&buffer, &length, &capacity, stringSpecBuf, "NaN");
                        }
                    }
                    break;
                case 'b':
                    {
                        const char* boolVal = "false";
                        if (IS_BOOL(val)) {
                            boolVal = AS_BOOL(val) ? "true" : "false";
                        }
                        appendFormatted(&buffer, &length, &capacity, stringSpecBuf, boolVal);
                    }
                    break;
                default:
                    appendFormatted(&buffer, &length, &capacity, "%s", specBuf);
                    break;
            }

            FREE_ARRAY(char, stringSpecBuf, specLen + 1);
            FREE_ARRAY(char, specBuf, specLen + 1);
        } else {
            buffer[length++] = formatStr->chars[i];
        }
    }

    buffer[length] = '\0';

    ObjString* result = copyString(buffer, length);
    FREE_ARRAY(char, buffer, capacity);

    return OBJ_VAL(result);
}

typedef struct {
    const char* set;
    int len;
    int i;
    int rangePos;
    int rangeEnd;
    bool inRange;
} SetIterator;

static void setIteratorInit(SetIterator* it, const char* set, int len) {
    it->set = set;
    it->len = len;
    it->i = 0;
    it->rangePos = 0;
    it->rangeEnd = 0;
    it->inRange = false;
}

static bool setIteratorNext(SetIterator* it, uint8_t* out) {
    while (it->i < it->len || it->inRange) {
        if (it->inRange) {
            *out = (uint8_t)it->rangePos++;
            if (it->rangePos > it->rangeEnd) it->inRange = false;
            return true;
        }

        if (it->i + 2 < it->len && it->set[it->i + 1] == '-') {
            uint8_t start = (uint8_t)it->set[it->i];
            uint8_t end = (uint8_t)it->set[it->i + 2];
            it->i += 3;
            if (start <= end) {
                it->rangePos = start;
                it->rangeEnd = end;
                it->inRange = true;
            }
            continue;
        }

        *out = (uint8_t)it->set[it->i++];
        return true;
    }
    return false;
}

//@ String
//: replace
// Replace a substring with another
// Requires:
//   String: target
//   String: replacement
// Returns:
//   String
Value stringReplaceNative(int argCount, Value* args) {
    if (argCount != 2 || !IS_STRING(args[0]) || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount == 2, "replace() expects two string arguments.");
        return NIL_VAL;
    }

    ObjString* self = AS_STRING(args[-1]);
    ObjString* target = AS_STRING(args[0]);
    ObjString* replacement = AS_STRING(args[1]);

    if (target->length == 0) {
        return OBJ_VAL(self);
    }

    // 1. count occurrences of target to calculate the exact new buffer size
    int count = 0;
    char* end = self->chars + self->length;
    char* ptr = self->chars;
    while (ptr <= end && (ptr = memmem(ptr, end - ptr, target->chars, target->length)) != NULL) {
        count++;
        ptr += target->length;
    }

    if (count == 0) {
        return OBJ_VAL(self); // nothing to replace
    }

    // 2. compute new length (handles expansion, shrinking, or deletion)
    int64_t newLength64 = (int64_t)self->length +
        (int64_t)count * ((int64_t)replacement->length - target->length);

    if (newLength64 < 0 || newLength64 > INT_MAX) {
        runtimeError("replace() result is too large.");
        return NIL_VAL;
    }

    int newLength = (int)newLength64;
    char* resultBuf = ALLOCATE(char, newLength + 1);

    // 3. build the new string using explicit lengths so embedded NUL bytes
    // are preserved instead of being treated as string terminators.
    char* dest = resultBuf;
    ptr = self->chars;
    char* next;

    while (ptr <= end && (next = memmem(ptr, end - ptr, target->chars, target->length)) != NULL) {
        int segmentLen = (int)(next - ptr);

        // copy preceding text segment
        memcpy(dest, ptr, segmentLen);
        dest += segmentLen;

        // copy replacement text (skipped or no-op if replacement->length is 0)
        if (replacement->length > 0) {
            memcpy(dest, replacement->chars, replacement->length);
            dest += replacement->length;
        }

        // advance past the target in the source string
        ptr = next + target->length;
    }

    // copy remaining
    int tailLen = (int)(end - ptr);
    memcpy(dest, ptr, tailLen);
    dest += tailLen;
    resultBuf[newLength] = '\0';

    return OBJ_VAL(takeString(resultBuf, newLength));
}

//@ String
//: tr
// Similar to the tr tool, converts characters from one set of characters to another.
// Requires:
//   String: set1
//   String: set2
Value stringTrNative(int argCount, Value* args) {
    if (argCount != 2 || !IS_STRING(args[0]) || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount == 2, "tr() expects two string arguments.");
        return NIL_VAL;
    }

    ObjString* self = AS_STRING(args[-1]);
    ObjString* fromStr = AS_STRING(args[0]);
    ObjString* toStr = AS_STRING(args[1]);

    uint8_t map[256];
    for (int i = 0; i < 256; i++) {
        map[i] = (uint8_t)i;
    }

    SetIterator fromIt, toIt;
    setIteratorInit(&fromIt, fromStr->chars, fromStr->length);
    setIteratorInit(&toIt, toStr->chars, toStr->length);

    uint8_t src, nextDst;
    uint8_t lastDst = 0;
    bool haveNextDst = setIteratorNext(&toIt, &nextDst);
    bool haveAnyDst = haveNextDst;

    while (setIteratorNext(&fromIt, &src)) {
        uint8_t dst;

        if (haveNextDst) {
            dst = nextDst;
            lastDst = dst;
            haveNextDst = setIteratorNext(&toIt, &nextDst);
        } else if (haveAnyDst) {
            dst = lastDst;
        } else {
            runtimeError("tr(): replacement set cannot be empty.");
            return NIL_VAL;
        }

        map[src] = dst;
    }

    char* resultBuf = ALLOCATE(char, self->length + 1);
    for (int i = 0; i < self->length; i++) {
        resultBuf[i] = (char)map[(uint8_t)self->chars[i]];
    }
    resultBuf[self->length] = '\0';

    return OBJ_VAL(takeString(resultBuf, self->length));
}

Value stringInitNative(int argCount, Value* args) {
    if (argCount < 1) return OBJ_VAL(copyString("", 0));

    Value result = valueToString(args[0]);
    if (!IS_STRING(result)) return NIL_VAL;

    return result;
}

//@ String
// String class. Will convert argment to string.
// Optional:
//   Value: val
// Returns:
//   String
void initStringClass() {
    /*
    ObjString* empty = copyString("", 0);
    push(OBJ_VAL(empty));
    empty->obj.klass = vm.stringClass;
    */

    defineNativeMethod(vm.stringClass, "init", stringInitNative);

#define X(name, func) defineNativeMethod(vm.stringClass, name, func);
    STRING_METHOD_LIST(X)
#undef X
    //pop();
}

#define MAP_METHOD_LIST(X) \
    X("keys", mapKeysNative) \
    X("values", mapValuesNative) \
    X("has", mapHasNative) \
    X("remove", mapRemoveNative) \
    X("delete", mapRemoveNative) \
    X("len", mapLenNative) \
    X("length", mapLenNative) \
    X("each", mapEachNative)

//@ Map
// Map/Hash table/Dictionary type.  Keys can be any type other than nil. Values can be any type.
// Constructor can take a list of values that are converted to key/value pairs. Must be an
// even number.
// Optional:
//   Array: vals
Value mapNativeConstructor(int argCount, Value* args) {
    if (argCount % 2 != 0) {
        ARG_ERROR("Map constructor requires an even number of key-value arguments.");
        return NIL_VAL;
    }
    
    ObjMap* map = newMap();
    push(OBJ_VAL(map));

    for (int i = 0; i < argCount; i += 2) {
        Value key = args[i];
        Value value = args[i+1];

        if (IS_NIL(key)) {
            TYPE_ERROR("Map keys cannot be nil.");
            pop();
            return NIL_VAL;
        }
        tableSet2(&map->items, key, value);
    }

    return pop();
}

//@ Map
//: keys
// Get list of keys
// Returns:
//   Array: list of keys
Value mapKeysNative(int argCount, Value* args) {
    ObjMap* map = AS_MAP(args[-1]);
    ObjArray* valuesArray = newArray();
    push(OBJ_VAL(valuesArray));

    for (int i = 0; i < map->items.capacity; i++) {
        Entry2* entry = &map->items.entries[i];
        if (!IS_NIL(entry->key)) {
            arrayAppend(valuesArray, entry->key);
        }
    }
    return pop();
}

//: values
// Get list of values
// Returns:
//   Array: list of values
Value mapValuesNative(int argCount, Value* args) {
    ObjMap* map = AS_MAP(args[-1]);
    ObjArray* valuesArray = newArray();
    push(OBJ_VAL(valuesArray));

    for (int i = 0; i < map->items.capacity; i++) {
        Entry2* entry = &map->items.entries[i];
        if (!IS_NIL(entry->key)) {
            arrayAppend(valuesArray, entry->value);
        }
    }
    return pop();
}

//: has
// Check if map has a key
// Returns:
//   Bool: true if key exists
Value mapHasNative(int argCount, Value* args) {
    if (argCount != 1 || IS_NIL(args[0])) {
        return BOOL_VAL(false);
    }

    ObjMap* map = AS_MAP(args[-1]);
    Value dummy;
    return BOOL_VAL(mapGetByValue(map, args[0], &dummy));
}

//: remove
// Remove keys from a map. Takes at least one argument.
// Requires:
//   Value: key
// Returns:
//   Map: removed keys
Value mapRemoveNative(int argCount, Value* args) {
    ObjMap* sourceMap = AS_MAP(args[-1]);
    ObjMap* deletedMap = newMap();
    push(OBJ_VAL(deletedMap));

    for (int i = 0; i < argCount; i++) {
        Value key = args[i];

        /*
        if (!IS_STRING(key)) {
            runtimeError("Map keys must be strings.");
            pop();
            return NIL_VAL;
        }
        */
        if (IS_NIL(key)) {
            TYPE_ERROR("Map keys cannot be nil.");
            pop();
            return NIL_VAL;
        }

        Value value;
        if (tableGet2(&sourceMap->items, key, &value)) {
            tableSet2(&deletedMap->items, key, value);
            tableDelete2(&sourceMap->items, key);
        }
    }

    return pop();
}

//: length
// Returns:
//   Integer: number of items
Value mapLenNative(int argCount, Value* args) {
    return INT_VAL(tableLiveCount2(&AS_MAP(args[-1])->items));
}

//: each
// Executes a callback on each key/value pair.
// Works on a copy of the map, so the map won't be modified by the callback.
// Returns:
//   Nil
Value mapEachNative(int argCount, Value* args) {
    GC_SCOPE;
    if (argCount < 1 || !IS_CLOSURE(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Map.each() expects a closure argument.");
        return NIL_VAL;
    }
    Value closure = args[0];
    ObjMap* map = AS_MAP(args[-1]);

    ObjArray* snapshot = newArray();
    pushTemp(OBJ_VAL(snapshot));

    for (int i = 0; i < map->items.capacity; i++) {
        Entry2* entry = &map->items.entries[i];
        if (IS_NIL(entry->key)) continue;
        arrayAppend(snapshot, entry->key);
        arrayAppend(snapshot, entry->value);
    }

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    for (int i = 0; i < snapshot->count; i += 2) {
        push(closure);
        push(snapshot->values[i]);
        push(snapshot->values[i + 1]);

        VM_CALLBACK_ENTER(priorFrameCount);

        if (callValue(closure, 2)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult res = run();
                VM_CALLBACK_CHECK_ERROR(res, oldExitDepth, callbackStackStart, priorFrameCount);
            }

            callbackStackStart[-1] = peek(0);
        }

        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    VM_CALLBACK_EXIT(oldExitDepth);

    return NIL_VAL;
}

//@ Map
// Map/Dictionary/Hash table of key/value entries.
void initMapClass() {
    /*
    ObjString* string = NULL;
    string = copyString("Map", 3);
    push(OBJ_VAL(string));
    vm.mapClass = newClass(string);
    */
    //vm.mapClass->superclass = vm.objectClass;
    vm.mapClass = defineBuiltinClass("Map", vm.objectClass, &vm.mapMetaClass, true);
    vm.mapClass->callHandler = mapNativeConstructor;
    //tableSet(&vm.globals, string, OBJ_VAL(vm.mapClass));

#define X(name, func) defineNativeMethod(vm.mapClass, name, func);
    MAP_METHOD_LIST(X)
#undef X
    //pop();
}

//@ Set
// Special case of Map. Values are ignored, can keep a count of number
// of times key has been added.
Value setNativeConstructor(int argCount, Value* args) {
    ObjSet* set = newSet();
    push(OBJ_VAL(set));

    for (int i = 0; i < argCount; i ++) {
        Value key = args[i];

        if (IS_NIL(key)) {
            TYPE_ERROR("Set keys cannot be nil.");
            pop();
            return NIL_VAL;
        }
        tableSet2(&set->items, key, INT_VAL(1));
    }

    return pop();
}

//: add
// Add a key to the set. If a multiset, adds or increments count.
// Returns:
//   Set
Value setAddNative(int argCount, Value* args) {
    if (argCount != 1) {
        ARG_ERROR("add() expects exactly 1 argument.");
        return NIL_VAL;
    }

    ObjSet* set = AS_SET(args[-1]);
    Value key = args[0];

    if (IS_NIL(key)) {
        TYPE_ERROR("Cannot use nil as a key in a Set.");
        return NIL_VAL;
    }

    Value count;
    bool found = tableGet2(&set->items, key, &count);

    if (set->isMultiset) {
        int64_t currentCount = found ? AS_INT(count) : 0;
        tableSet2(&set->items, key, INT_VAL(currentCount + 1));
    } else {
        if (!found) {
            tableSet2(&set->items, key, INT_VAL(1));
        }
    }
    return args[-1];
}

/*
void setRemove(ObjSet* set, Value val) {
    Value count;
    if (!tableGet2(&set->items, val, &count)) return;

    if (set->isMultiset) {
        int64_t c = AS_INT(count);
        if (c > 1)  {
            tableSet2(&set->items, val, INT_VAL(c - 1));
        } else {
            tableDelete2(&set->items, val);
        }
    } else {
        tableDelete2(&set->items, val);
    }
}
*/

//: count
// Gets count of a key, 1 if not a multiset
// Returns:
//   Integer: count
Value setCountNative(int argCount, Value* args) {
    ObjSet* set = AS_SET(args[-1]);
    Value key = args[0];

    if (IS_NIL(key)) {
        TYPE_ERROR("Cannot use nil as a key in a Set.");
        return NIL_VAL;
    }

    Value count;
    if (!tableGet2(&set->items, key, &count)) {
        return INT_VAL(0);
    }
    return set->isMultiset ? count : INT_VAL(1);
}

//: remove
// Removes a key from a set, regardless of whether it is a multiset or not
// Returns:
//   Value: removed key
Value setRemoveNative(int argCount, Value* args) {
    if (argCount != 1) {
        ARG_ERROR("Expected 1 argument, but got %d.", argCount);
        return NIL_VAL;
    }

    ObjSet* set = AS_SET(args[-1]);
    Value key = args[0];

    if (IS_NIL(key)) {
        TYPE_ERROR("Cannot remove nil from a Set.");
        return NIL_VAL;
    }

    bool removed = tableDelete2(&set->items, key);

    return BOOL_VAL(removed);
}

//: has
// Checks if key is present
// Returns:
//   Bool
Value setHasNative(int argCount, Value* args) {
    if (argCount != 1) {
        ARG_ERROR("has() expects exactly 1 argument.");
        return NIL_VAL;
    }

    ObjSet* set = AS_SET(args[-1]);
    Value key = args[0];

    Value value;
    bool found = tableGet2(&set->items, key, &value);

    return BOOL_VAL(found);
}

//: length
// Gets length of set
// Returns:
//   Integer: length
Value setLengthNative(int argCount, Value* args) {
    ObjSet* set = AS_SET(args[-1]);
    return INT_VAL(tableLiveCount2(&set->items));
}

//: set_multiset
// Designates this set as multiset. Can only be changed if there are no items in set.
// Returns:
//   Bool: whether setting to multiset was successful
Value setMultisetNative(int argCount, Value* args) {
    ObjSet* set = AS_SET(args[-1]);
    if (tableLiveCount2(&set->items) > 0)  {
        runtimeError("Cannot change a non-empty set to multiset.");
        return BOOL_VAL(false);
    }

    set->isMultiset = true;
    return BOOL_VAL(true);
}

//: keys
// Gets list of keys from set
// Returns:
//   Array: list of keys
Value setKeysNative(int argCount, Value* args) {
    ObjSet* set = AS_SET(args[-1]);
    ObjArray* array = newArray();
    push(OBJ_VAL(array));

    for (int i = 0; i < set->items.capacity; i++) {
        Entry2* entry = &set->items.entries[i];

        if (IS_NIL(entry->key)) continue;
        arrayAppend(array, entry->key);
    }

    pop();
    return OBJ_VAL(array);
}

//: to_map
// Converts set to a regular map. Returns a new map.
// Values are either count for a multiset, or 1 for a plain set.
// Returns:
//   Map: from original set
Value setToMapNative(int argCount, Value* args) {
    ObjSet* set = AS_SET(args[-1]);

    ObjMap* map = newMap();
    push(OBJ_VAL(map));

    for (int i = 0; i < set->items.capacity; i++) {
        Entry2* entry = &set->items.entries[i];

        if (IS_NIL(entry->key)) continue;

        Value val = set->isMultiset ? entry->value : INT_VAL(1);

        mapSet(map, entry->key, val);
        //tableSet2(&map->items, entry->key, val);
    }

    pop();
    return OBJ_VAL(map);
}

void initSetClass() {
    /*
    ObjString* string = NULL;
    string = copyString("Set", 3);
    push(OBJ_VAL(string));

    vm.setClass = newClass(string);
    */
    vm.setClass = defineBuiltinClass("Set", vm.objectClass, &vm.setMetaClass, true);
    vm.setClass->callHandler = setNativeConstructor;
    //tableSet(&vm.globals, string, OBJ_VAL(vm.setClass));

    defineNativeMethod(vm.setClass, "add", setAddNative);
    defineNativeMethod(vm.setClass, "keys", setKeysNative);
    defineNativeMethod(vm.setClass, "remove", setRemoveNative);
    defineNativeMethod(vm.setClass, "has", setHasNative);
    defineNativeMethod(vm.setClass, "count", setCountNative);
    defineNativeMethod(vm.setClass, "len", setLengthNative);
    defineNativeMethod(vm.setClass, "length", setLengthNative);
    defineNativeMethod(vm.setClass, "set_multiset", setMultisetNative);
    defineNativeMethod(vm.setClass, "to_map", setToMapNative);
}

#define MATH_NUMBER_METHOD_LIST(X) \
    X("sqrt", mathSqrtNative) \
    X("abs", mathAbsNative) \
    X("floor", mathFloorNative) \
    X("ceil", mathCeilNative) \
    X("exp", mathExpNative) \
    X("sin", mathSinNative) \
    X("tan", mathTanNative) \
    X("atan2", mathAtan2Native) \
    X("cos", mathCosNative) \
    X("acos", mathAcosNative) \
    X("round", mathRoundNative) \
    X("random", mathRandomNative) \
    X("min", mathMinNative) \
    X("max", mathMaxNative) \
    X("to_fixed", numberToFixedNative)

#define MATH_INT_ONLY_METHOD_LIST(X) \
    X("bit_test", bitTestNative) \
    X("hex", hexNative) \
    X("oct", octNative) \
    X("bin", binNative) 

#define MATH_STATIC_ONLY_METHOD_LIST(X) \
    X("parse", mathParseNative) \
    X("from_hex", fromHexNative) \
    X("from_bin", fromBinNative) \
    X("to_float", toFloatNative)


//    X("to_int", numberToIntNative)

/*
#define EXTRACT_MATH_OP(outVar, funcName) \
    double outVar; \
    if (IS_INT(args[-1])) { \
        outVar = (double)AS_INT(args[-1]); \
    } else if (IS_FLOAT(args[-1])) { \
        outVar = AS_FLOAT(args[-1]); \
    } else if (argCount > 0 && IS_INT(args[0])) { \
        outVar = (double)AS_INT(args[0]); \
    } else if (argCount > 0 && IS_FLOAT(args[0])) { \
        outVar = AS_FLOAT(args[0]); \
    } else { \
        TYPE_ERROR(funcName "() expects a numeric receiver or a numeric argument."); \
        return NIL_VAL; \
    }
    */

#define EXTRACT_MATH_OP(outVar, funcName) \
    double outVar; \
    if (IS_NUMERIC(args[-1])) { \
        outVar = AS_NUMERIC(args[-1]); \
    } else if (argCount > 0 && IS_NUMERIC(args[0])) { \
        outVar = AS_NUMERIC(args[0]); \
    } else { \
        TYPE_ERROR(funcName "() expects a numeric receiver or a numeric argument."); \
        return NIL_VAL; \
    }

//@ Math
// Math class encompassing many math functions

//@ Integer
// Integer class for oop methods on Integers

//@ Float
// Float class for oop methods on Floats

//@ Number
// Number class for oop methods on any Number type, Integers or Floats

//@ Math
//: sqrt
// Get sqrt of value
// Requires:
//   Number: val
// Returns:
//   Float: sqrt of value

//@ Number
//: sqrt
// Get sqrt of number
// Returns:
//   Float: sqrt of value
Value mathSqrtNative(int argCount, Value* args) {
    EXTRACT_MATH_OP(val, "sqrt");
    return FLOAT_VAL(sqrt(val));
}

//@ Math
//: abs
// Get absolute value of number
// Requires:
//   Number: val
// Returns:
//   Number

//@ Number
//: abs
// Get absolute value
// Returns:
//   Number
Value mathAbsNative(int argCount, Value* args) {
    //EXTRACT_MATH_OP(val, "abs");
    Value target = IS_NUMERIC(args[-1]) ? args[-1] :
        (argCount > 0 && IS_NUMERIC(args[0]) ? args[0] : NIL_VAL);

    if (IS_INT(target)) {
        int64_t v = AS_INT(target);
        return INT_VAL(v < 0 ? -v : v);
    } else if (IS_FLOAT(target)) {
        double v = AS_FLOAT(target);
        return FLOAT_VAL(fabs(v));
    }

    TYPE_ERROR("abs() expects a numeric receiver or a numeric argument.");
    return NIL_VAL;
}

//@ Math
//: floor
// Get whole number less than current value. Returns int if it fits in int64,
// otherwise float.
// Requires:
//   Number: val
// Returns:
//   Integer or Float

//@ Number
//: floor
// Get whole number less than current value. Returns int if it fits in int64,
// otherwise float.
// Returns:
//   Integer or Float
Value mathFloorNative(int argCount, Value* args) {
    if (IS_INT(args[-1])) {
        return args[-1];
    }
    if (IS_FLOAT(args[-1])) {
        double result = floor(AS_FLOAT(args[-1]));
        if (result >= (double)INT64_MIN && result <= (double)INT64_MAX) {
            return INT_VAL((int64_t)result);
        }
        return FLOAT_VAL(result);
    }

    if (argCount > 0) {
        if (IS_INT(args[0])) {
            return args[0];
        }
        if (IS_FLOAT(args[0])) {
            double result = floor(AS_FLOAT(args[0]));
            if (result >= (double)INT64_MIN && result <= (double)INT64_MAX) {
                return INT_VAL((int64_t)result);
            }
            return FLOAT_VAL(result);
        }
    }

    TYPE_ERROR("floor() expects a numeric receiver or argument.");
    return NIL_VAL;
}

//@ Math
//: ceil
// Get whole number greater than current value. Returns int if it fits in int64,
// otherwise float.
// Requires:
//   Number: val
// Returns:
//   Integer or Float

//@ Number
//: ceil
// Get whole number greater than current value. Returns int if it fits in int64,
// otherwise float.
// Returns:
//   Integer or Float
Value mathCeilNative(int argCount, Value* args) {
    if (IS_INT(args[-1])) {
        return args[-1];
    }
    if (IS_FLOAT(args[-1])) {
        double result = ceil(AS_FLOAT(args[-1]));
        if (result >= (double)INT64_MIN && result <= (double)INT64_MAX) {
            return INT_VAL((int64_t)result);
        }
        return FLOAT_VAL(result);
    }

    if (argCount > 0) {
        if (IS_INT(args[0])) {
            return args[0];
        }
        if (IS_FLOAT(args[0])) {
            double result = ceil(AS_FLOAT(args[0]));
            if (result >= (double)INT64_MIN && result <= (double)INT64_MAX) {
                return INT_VAL((int64_t)result);
            }
            return FLOAT_VAL(result);
        }
    }

    TYPE_ERROR("ceil() expects a numeric receiver or argument.");
    return NIL_VAL;
}

//@ Math
//: random
// Gets a random number between [0, 1), or between [0, max), or between [min, max)
// Optional:
//   Number: min
//   Number: max
// Returns:
//   Float or Integer

//@ Number
//: random
// Gets a random number between [0, 1), or between [0, max), or between [min, max)
// Optional:
//   Number: max
// Returns:
//   Float or Integer
Value mathRandomNative(int argCount, Value* args) {
    // variant 1: zero arguments / static Math.random() -> float [0, 1)
    if (argCount == 0 && !IS_INT(args[-1]) && !IS_FLOAT(args[-1])) {
        double r = (double)rand();
        double m = (double)RAND_MAX;
        return FLOAT_VAL(r / (m + 1.0));
    }

    // variant 2: single argument or instance method x.random()
    if (argCount == 1 || (argCount == 0 && (IS_INT(args[-1]) || IS_FLOAT(args[-1])))) {
        Value bound = (argCount > 0) ? args[0] : args[-1];

        // integer max: returns [0, max) as VAL_INT
        if (IS_INT(bound)) {
            int64_t max = AS_INT(bound);
            if (max <= 0) return INT_VAL(0);

            // expand 15-bit rand() to 30-bit for larger integer ranges
            uint64_t r = ((uint64_t)rand() << 15) | (uint64_t)rand();
            return INT_VAL((int64_t)(r % (uint64_t)max));
        }

        // exact integer float max: returns [0, max) as VAL_INT
        if (IS_FLOAT(bound) && isExactInteger(AS_FLOAT(bound))) {
            int64_t max = (int64_t)AS_FLOAT(bound);
            if (max <= 0) return INT_VAL(0);

            uint64_t r = ((uint64_t)rand() << 15) | (uint64_t)rand();
            return INT_VAL((int64_t)(r % (uint64_t)max));
        }

        // continuous float max: returns [0, max) as VAL_FLOAT
        if (IS_FLOAT(bound)) {
            double max = AS_FLOAT(bound);
            double r = (double)rand() / ((double)RAND_MAX + 1.0);
            return FLOAT_VAL(r * max);
        }
    }

    // variant 3: two arguments: Math.random(min, max) or min.random(max)
    Value minVal = args[-1];
    Value maxVal = args[0];

    // if receiver was a math object, min is args[0] and max is args[1]
    if (argCount >= 2 && !IS_INT(minVal) && !(IS_FLOAT(minVal))) {
        minVal = args[0];
        maxVal = args[1];
    }

    // both integer range: returns [min, max) as VAL_INT
    bool minIsInt = isIntegral(minVal);
    bool maxIsInt = isIntegral(maxVal);

    if (minIsInt && maxIsInt) {
        int64_t min = valueToInt64(minVal);
        int64_t max = valueToInt64(maxVal);

        if (min >= max) return INT_VAL(min);

        uint64_t range = (uint64_t)(max - min);
        uint64_t r = ((uint64_t)rand() << 15) | (uint64_t)rand();
        return INT_VAL(min + (int64_t)(r % range));
    }

    // floating range: returns [min, max) as VAL_FLOAT
    double min = AS_NUMERIC(minVal);
    double max = AS_NUMERIC(maxVal);

    if (min >= max) return FLOAT_VAL(min);

    double r = (double)rand() / ((double)RAND_MAX + 1.0);
    return FLOAT_VAL(min + r * (max - min));
}

//@ Math
//: exp
// Get exp of number
// Requires:
//   Number: val
// Returns:
//   Float

//@ Number
//: exp
// Get exp of number
// Returns:
//   Float
Value mathExpNative(int argCount, Value* args) {
    EXTRACT_MATH_OP(val, "exp");
    return FLOAT_VAL(exp(val));
}

//@ Math
//: hex
// Get hex string value of number.  Number must be integer, or float that is an exact integer value.
// Requires:
//   Number: val
// Returns:
//   String: hex value

//@ Integer
//: hex
// Get hex string value of an integer.
// Returns:
//   String: hex value
Value hexNative(int argCount, Value* args) {
    uint64_t num;
    int precision = 1;
    bool prefix = true;

#define EXTRACT_HEX_NUM(val, outNum) \
    if (IS_INT(val)) { \
        outNum = (uint64_t)AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        outNum = (uint64_t)AS_FLOAT(val); \
    } else { \
        TYPE_ERROR("hex() expects an integer or float with an exact integer value."); \
        return NIL_VAL; \
    }

    if (IS_NUMERIC(args[-1])) {
        EXTRACT_HEX_NUM(args[-1], num);

        if (argCount >= 1) {
            if (IS_INT(args[0])) {
                precision = (int)AS_INT(args[0]);
            } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
                precision = (int)AS_FLOAT(args[0]);
            }
        }
        if (argCount >= 2 && IS_BOOL(args[1])) {
            prefix = AS_BOOL(args[1]);
        }
    } else {
        // static call Math.hex(255) or Math.hex(255, 4, false)
        if (argCount < 1) {
            ARG_ERROR("hex() requires at least one numeric argument when called statically.");
            return NIL_VAL;
        }
        EXTRACT_HEX_NUM(args[0], num);

        if (argCount >= 2) {
            if (IS_INT(args[1])) {
                precision = (int)AS_INT(args[1]);
            } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
                precision = (int)AS_FLOAT(args[1]);
            }
        }
        if (argCount >= 3 && IS_BOOL(args[2])) prefix = AS_BOOL(args[2]);
    }

#undef EXTRACT_HEX_NUM

    if (precision < 1) precision = 1;
    if (precision > 32) precision = 32;

    char buffer[64];
    int len;
    if (prefix)
        len = snprintf(buffer, sizeof(buffer), "0x%.*llx", precision, (unsigned long long)num);
    else
        len = snprintf(buffer, sizeof(buffer), "%.*llx", precision, (unsigned long long)num);

    if (len < 0 || len >= (int)sizeof(buffer)) return NIL_VAL;

    return OBJ_VAL(copyString(buffer, len));
}

//@ Math
//: oct
// Get octal string value of number.  Number must be integer, or float that is an exact integer value.
// Requires:
//   Number: val
// Returns:
//   String: octal string

//@ Integer
//: oct
// Get octal string value of number.
// Returns:
//   String: octal string
Value octNative(int argCount, Value* args) {
    uint64_t num;
    int precision = 1;

#define EXTRACT_OCT_NUM(val, outNum) \
    if (IS_INT(val)) { \
        outNum = (uint64_t)AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        outNum = (uint64_t)AS_FLOAT(val); \
    } else { \
        return NIL_VAL; \
    }

    // instance method (64.oct() or 64.oct(3))
    if (IS_NUMERIC(args[-1])) {
        EXTRACT_OCT_NUM(args[-1], num);

        if (argCount >= 1) {
            if (IS_INT(args[0])) {
                precision = (int)AS_INT(args[0]);
            } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
                precision = (int)AS_FLOAT(args[0]);
            }
        }
    } else {
        // static call: Math.oct(64) or Math.oct(64, 3)
        if (argCount < 1) {
            ARG_ERROR("oct() requires at least one numeric argument when called statically.");
            return NIL_VAL;
        }
        EXTRACT_OCT_NUM(args[0], num);

        if (argCount >= 2) {
            if (IS_INT(args[1])) {
                precision = (int)AS_INT(args[1]);
            } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
                precision = (int)AS_FLOAT(args[1]);
            }
        }
    }

#undef EXTRACT_OCT_NUM

    if (precision < 1) precision = 1;
    if (precision > 32) precision = 32;

    char buffer[64];
    int len = snprintf(buffer, sizeof(buffer), "0%.*llo", precision, (unsigned long long)num);

    if (len < 0 || len >= (int)sizeof(buffer)) return NIL_VAL;

    return OBJ_VAL(copyString(buffer, len));
}

//@ Math
//: bin
// Get octal string value of number.  Number must be integer, or float that is an exact integer value.
// Requires:
//   Number: val
// Returns:
//   String: binary string

//@ Integer
//: bin
// Get octal string value of integer.
// Returns:
//   String: binary string
Value binNative(int argCount, Value* args) {
    uint64_t num;
    int min_bits = 1;

#define EXTRACT_BIN_NUM(val, outNum) \
    if (IS_INT(val)) { \
        outNum = (uint64_t)AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        outNum = (uint64_t)AS_FLOAT(val); \
    } else { \
        return NIL_VAL; \
    }

    // instance method 5.bin() or 5.bin(8)
    if (IS_NUMERIC(args[-1])) {
        EXTRACT_BIN_NUM(args[-1], num);

        if (argCount >= 1) {
            if (IS_INT(args[0])) {
                min_bits = (int)AS_INT(args[0]);
            } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
                min_bits = (int)AS_FLOAT(args[0]);
            }
        }
    } else {
        // static call: Math.bin(5) or Math.bin(5, 8))
        if (argCount < 1) {
            ARG_ERROR("bin() requires at least one numeric argument when called statically.");
            return NIL_VAL;
        }
        EXTRACT_BIN_NUM(args[0], num);

        if (argCount >= 2) {
            if (IS_INT(args[1])) {
                min_bits = (int)AS_INT(args[1]);
            } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
                min_bits = (int)AS_FLOAT(args[1]);
            }
        }
    }

#undef EXTRACT_BIN_NUM

    if (min_bits > 64) min_bits = 64;
    if (min_bits < 1) min_bits = 1;

    char buffer[70];
    char* p = buffer;
    *p++ = '0';
    *p++ = 'b';

    int highest_bit = 0;
    for (int i = 63; i >= 0; i--) {
        if ((num >> i) & 1) {
            highest_bit = i;
            break;
        }
    }
    int start_bit = (highest_bit >= min_bits) ? highest_bit : min_bits - 1;

    for (int i = start_bit; i >= 0; i--) {
        *p++ = ((num >> i) & 1) ? '1' : '0';
    }
    *p = '\0';

    return OBJ_VAL(copyString(buffer, (int)(p - buffer)));
}

//@ Math
//: bit_test
// Test bit x (from right) in value. Returns true if set, false if not.
// Requires:
//   Integer: val
//   Integer: bit
// Returns:
//   Bool: true if set

//@ Integer
//: bit_test
// Test bit x (from right) in value. Returns true if set, false if not.
// Requires:
//   Integer: bit
// Returns:
//   Bool: true if set
Value bitTestNative(int argCount, Value* args) {
    uint64_t num;
    int64_t bit;

#define EXTRACT_INT_VAL(val, outNum) \
    if (IS_INT(val)) { \
        outNum = (uint64_t)AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        outNum = (uint64_t)AS_FLOAT(val); \
    } else { \
        TYPE_ERROR("Expected an integer number argument."); \
        return NIL_VAL; \
    }

    if (IS_NUMERIC(args[-1])) {
        // instance / method call context: x.bit_test(bit)
        if (argCount < 1) {
            ARG_ERROR("bit_test requires a bit position argument.");
            return NIL_VAL;
        }
        EXTRACT_INT_VAL(args[-1], num);

        int64_t rawBit;
        EXTRACT_INT_VAL(args[0], rawBit);
        bit = rawBit;
    } else {
        // static call: Math.bit_test(num, bit)
        if (argCount < 2) {
            ARG_ERROR("bit_test requires a target number and a bit position argument.");
            return NIL_VAL;
        }
        EXTRACT_INT_VAL(args[0], num);

        int64_t rawBit;
        EXTRACT_INT_VAL(args[1], rawBit);
        bit = rawBit;
    }

#undef EXTRACT_INT_VAL

    if (bit < 0 || bit > 63) return BOOL_VAL(false);

    return BOOL_VAL(((num >> bit) & 1U) != 0);
}

//@ Math
//: min
// Gets min value between two values
// Requires:
//   Number: a
//   Number: b
// Returns:
//   Number: smallest number

//@ Number
//: min
// Gets min value between two values
// Requires:
//   Number: b
// Returns:
//   Number: smallest number
Value mathMinNative(int argCount, Value* args) {
    Value a, b;

    if (IS_NUMERIC(args[-1])) {
        if (argCount < 1) {
            ARG_ERROR("min() requires a second numeric argument when called as a method.");
            return NIL_VAL;
        }
        a = args[-1];
        b = args[0];
    } else {
        if (argCount < 2) {
            ARG_ERROR("min() requires two numeric arguments when called statically.");
            return NIL_VAL;
        }
        a = args[0];
        b = args[1];
    }

    if (!IS_NUMERIC(a) || !IS_NUMERIC(b)) {
        TYPE_ERROR("min() expects numeric arguments.");
        return NIL_VAL;
    }

    if (IS_INT(a) && IS_INT(b)) {
        int64_t ia = AS_INT(a);
        int64_t ib = AS_INT(b);
        return INT_VAL(ia < ib ? ia : ib);
    }

    double da = AS_NUMERIC(a);
    double db = AS_NUMERIC(b);

    return FLOAT_VAL(fmin(da, db));
}

//@ Math
//: max
// Gets max value between two values
// Requires:
//   Number: a
//   Number: b
// Returns:
//   Number: largest number

//@ Number
//: max
// Gets max value between two values
// Requires:
//   Number: b
// Returns:
//   Number: largest number
Value mathMaxNative(int argCount, Value* args) {
    Value a, b;

    if (IS_NUMERIC(args[-1])) {
        if (argCount < 1) {
            ARG_ERROR("max() requires a second numeric argument when called as a method.");
            return NIL_VAL;
        }
        a = args[-1];
        b = args[0];
    } else {
        if (argCount < 2) {
            ARG_ERROR("max() requires two numeric arguments when called statically.");
            return NIL_VAL;
        }
        a = args[0];
        b = args[1];
    }

    if (!IS_NUMERIC(a) || !IS_NUMERIC(b)) {
        TYPE_ERROR("max() expects numeric arguments.");
        return NIL_VAL;
    }

    if (IS_INT(a) && IS_INT(b)) {
        int64_t ia = AS_INT(a);
        int64_t ib = AS_INT(b);
        return INT_VAL(ia > ib ? ia : ib);
    }

    double da = AS_NUMERIC(a);
    double db = AS_NUMERIC(b);

    return FLOAT_VAL(fmax(da, db));
}

//@ Math
//: parse
// Parse a string into a Integer or Float, in a specific base (default 10)
// Requires:
//   String: str
// Optional:
//   Integer: base
// Returns:
//   Number

//@ String
//: parse
// Parse a string into a Integer or Float, in a specific base (default 10)
// Optional:
//   Integer: base
// Returns:
//   Number
Value mathParseNative(int argCount, Value* args) {
    ObjString* strObj = NULL;
    int base = 10;

#define EXTRACT_BASE(val) \
    if (IS_INT(val)) { \
        base = (int)AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        base = (int)AS_FLOAT(val); \
    }

    if (IS_STRING(args[-1])) {
        strObj = AS_STRING(args[-1]);
        if (argCount >= 1) {
            EXTRACT_BASE(args[0]);
        }
    } else {
        if (argCount < 1 || !IS_STRING(args[0])) {
            ARG_OR_TYPE_ERROR(argCount >= 1, "parse() expects a string target.");
            return NIL_VAL;
        }
        strObj = AS_STRING(args[0]);
        if (argCount >= 2) {
            EXTRACT_BASE(args[1]);
        }
    }

#undef EXTRACT_BASE

    if (base != 0 && (base < 2 || base > 36)) {
        runtimeError("parse() base must be 0 or between 2 and 36.");
        return NIL_VAL;
    }

    const char* str = strObj->chars;

    while (*str == ' ' || *str == '\t' || *str == '\n' || *str == '\r') {
        str++;
    }

    if (*str == '\0') return NIL_VAL;

    char* endptr;
    errno = 0;

    int64_t intResult = strtoll(str, &endptr, base);

    if (endptr != str && *endptr == '\0' && errno != ERANGE) {
        return INT_VAL(intResult);
    }

    if (base == 0 || base == 10) {
        errno = 0;
        double floatResult = strtod(str, &endptr);

        if (endptr != str) {
            while (*endptr == ' ' || *endptr == '\t' || *endptr == '\n' || *endptr == '\r') {
                endptr++;
            }
            if (*endptr == '\0') {
                return FLOAT_VAL(floatResult);
            }
        }
    }

    return NIL_VAL;
}

//@ Math
//: from_hex
// Converts a hex string to an Integer
// Requires:
//   String: val
// Returns:
//   Integer

//@ String
//: from_hex
// Converts a hex string to an Integer
// Returns:
//   Integer
Value fromHexNative(int argCount, Value* args) {
    ObjString* strObj = NULL;

    if (IS_STRING(args[-1])) {
        strObj = AS_STRING(args[-1]);
    } else {
        if (argCount != 1 || !IS_STRING(args[0])) {
            ARG_OR_TYPE_ERROR(argCount == 1, "from_hex() expects a string target.");
            return NIL_VAL;
        }
        strObj = AS_STRING(args[0]);
    }

    const char* str = strObj->chars;
    char* endptr;

    unsigned long long result = strtoull(str, &endptr, 16);

    if (str == endptr) return NIL_VAL;

    if (result <= (unsigned long long)INT64_MAX) {
        return INT_VAL((int64_t)result);
    }

    return FLOAT_VAL((double)result);
}

//@ Math
//: from_bin
// Converts a hex string to an Integer
// Requires:
//   String: val
// Returns:
//   Integer

//@ String
//: from_bin
// Converts a hex string to an Integer
// Returns:
//   Integer
Value fromBinNative(int argCount, Value* args) {
    ObjString* strObj = NULL;

    if (IS_STRING(args[-1])) {
        strObj = AS_STRING(args[-1]);
    } else {
        if (argCount < 1 || !IS_STRING(args[0])) {
            ARG_OR_TYPE_ERROR(argCount >= 1, "from_bin() expects a string target.");
            return NIL_VAL;
        }
        strObj = AS_STRING(args[0]);
    }

    const char* str = strObj->chars;

    // skip "0b" or "0B" prefix if present
    if (str[0] == '0' && (str[1] == 'b' || str[1] == 'B')) {
        str += 2;
    }

    char* endptr;
    unsigned long long result = strtoull(str, &endptr, 2);

    if (str == endptr) return NIL_VAL;

    if (result <= (unsigned long long)INT64_MAX) {
        return INT_VAL((int64_t)result);
    }

    return FLOAT_VAL((double)result);
}

//@ Math
//: round
// Round value to specific decimal places, default 0
// Requires:
//   Number: val
// Optional:
//   Integer: places
// Returns:
//   Number: rounded number

//@ Number
//: round
// Round value to specific decimal places, default 0
// Optional:
//   Integer: places
// Returns:
//   Number: rounded number
Value mathRoundNative(int argCount, Value* args) {
    double val;
    int decimals = 0;
    bool hasDecimals = false;

#define EXTRACT_DECIMALS(v) \
    if (IS_INT(v)) { \
        decimals = (int)AS_INT(v) ; \
        hasDecimals = true; \
    } else if (IS_FLOAT(v) && isExactInteger(AS_FLOAT(v))) { \
        decimals = (int)AS_FLOAT(v); \
        hasDecimals = true; \
    } else { \
        TYPE_ERROR("round() decimals argument must be an integer."); \
        return NIL_VAL; \
    }

    if (IS_NUMERIC(args[-1])) {
        if (argCount == 0 && IS_INT(args[-1])) {
            return args[-1];
        }
        val = AS_NUMERIC(args[-1]);
        if (argCount >= 1) {
            EXTRACT_DECIMALS(args[0]);
        }
    } else {
        if (argCount < 1 || !IS_NUMERIC(args[0])) {
            ARG_OR_TYPE_ERROR(argCount >= 1, "round() expects a numeric receiver or argument.");
            return NIL_VAL;
        }
        val = AS_NUMERIC(args[0]);
        if (argCount >= 2) {
            EXTRACT_DECIMALS(args[1]);
        }
    }
#undef EXTRACT_DECIMALS

    if (!isfinite(val)) return FLOAT_VAL(val);

    // case 1: no decimal places requested (eg val.round())
    // returns integer if within 64-bit bounds to keep whole numbers typed as integer
    if (!hasDecimals || decimals == 0) {
        double rounded = round(val);
        if (rounded >= (double)INT64_MIN && rounded <= (double)INT64_MAX) {
            return INT_VAL((int64_t)rounded);
        }
        return FLOAT_VAL(rounded);
    }

    if (decimals < 0) {
        double factor = pow(10.0, -decimals);
        double rounded = round(val / factor) * factor;
        return FLOAT_VAL(rounded);
    }

    // case 2: rounding to specific decimal places (eg val.round(2))
    //if (decimals < 0) decimals = 0;
    //if (decimals > 20) decimals = 20;
    if (decimals > 15) decimals = 15; // cap at max precision for double
    
    char buf[64];
    snprintf(buf, sizeof(buf), "%.*f", decimals, val);
    double rounded = strtod(buf, NULL);

    return FLOAT_VAL(rounded);
}

Value valueToFloat(Value val) {
    if (IS_FLOAT(val)) return val;

    if (IS_INT(val)) {
        return FLOAT_VAL((double)AS_INT(val));
    }

    if (IS_BOOL(val)) {
        return FLOAT_VAL(AS_BOOL(val) ? 1.0 : 0.0);
    }

    if (IS_STRING(val)) {
        const char* str = AS_CSTRING(val);
        char* endptr;
        errno = 0;

        double d = strtod(str, &endptr);

        if (endptr != str) {
            return FLOAT_VAL(d);
        }
    }
    return FLOAT_VAL(0.0);
}

// also callhandler/constructor
Value toNumberNative(int argCount, Value* args) {
    runtimeError("Cannot instantiate abstrace class 'Number'. Use Integer() or Float() instead.");
    return NIL_VAL;
}

//@ Float
// Float class, pseudo class for floats, handles IEEE 754 double
Value toFloatNative(int argCount, Value* args) {
    Value target = NIL_VAL;

    if (IS_NUMERIC(args[-1]) || IS_STRING(args[-1]) || IS_BOOL(args[-1]) || IS_NIL(args[-1])) {
        target = args[-1];
    } else if (argCount > 0) {
        target = args[0];
    } else {
        return FLOAT_VAL(0.0);
    }

    if (IS_FLOAT(target)) {
        return target;
    }
    if (IS_INT(target)) {
        return FLOAT_VAL((double)AS_INT(target));
    }
    if (IS_BOOL(target)) {
        return FLOAT_VAL(AS_BOOL(target) ? 1.0 : 0.0);
    }
    if (IS_NIL(target)) {
        return FLOAT_VAL(0.0);
    }

    if (IS_STRING(target)) {
        const char* str = AS_CSTRING(target);
        char* end;
        errno = 0;

        double val = strtod(str, &end);

        if (str == end) {
            return FLOAT_VAL(0.0);
        }
        return FLOAT_VAL(val);
    }

    TYPE_ERROR("to_float() cannot convert given type.");
    return NIL_VAL;
}

//@ Math
//: sin
// Get sin of value
// Requires:
//   Number: val
// Returns:
//   Float

//@ Number
//: sin
// Get sin of value
// Returns:
//   Float
Value mathSinNative(int argCount, Value* args) {
    EXTRACT_MATH_OP(val, "sin");
    return FLOAT_VAL(sin(val));
}

//@ Math
//: tan
// Get tan of value
// Requires:
//   Number: val
// Returns:
//   Float

//@ Number
//: tan
// Get tan of value
// Returns:
//   Float
Value mathTanNative(int argCount, Value* args) {
    EXTRACT_MATH_OP(val, "tan");
    return FLOAT_VAL(tan(val));
}

//@ Math
//: atan2
// Get atan2 of two values
// Requires:
//   Number: x
//   Number: y
// Returns:
//   Float

//@ Number
//: atan2
// Get atan2 of two values
// Requires:
//   Number: x
// Returns:
//   Float
Value mathAtan2Native(int argCount, Value* args) {
    double y, x;

#define EXTRACT_DOUBLE(val, outDbl) \
    if (IS_NUMERIC(val)) { \
        outDbl = AS_NUMERIC(val); \
    } else { \
        TYPE_ERROR("atan2() requires numeric arguments."); \
        return NIL_VAL; \
    }
       
    if (IS_NUMERIC(args[-1])) {
        if (argCount < 1) {
            ARG_ERROR("atan2() expects 1 argument when called as a method.");
            return NIL_VAL;
        }
        EXTRACT_DOUBLE(args[-1], y);
        EXTRACT_DOUBLE(args[0], x);
    } else {
        if (argCount < 2) {
            ARG_ERROR("atan2() expects two number arguments when called statically.");
            return NIL_VAL;
        }
        EXTRACT_DOUBLE(args[0], y);
        EXTRACT_DOUBLE(args[1], x);
    }
#undef EXTRACT_DOUBLE

    return FLOAT_VAL(atan2(y, x));
}

//@ Math
//: cos
// Get cos of value
// Requires:
//   Number: val
// Returns:
//   Float

//@ Number
//: cos
// Get cos of value
// Returns:
//   Float
Value mathCosNative(int argCount, Value* args) {
    EXTRACT_MATH_OP(val, "cos");
    return FLOAT_VAL(cos(val));
}

//@ Math
//: acos
// Get acos of value
// Requires:
//   Number: val
// Returns:
//   Float

//@ Number
//: acos
// Get acos of value
// Returns:
//   Float
Value mathAcosNative(int argCount, Value* args) {
    EXTRACT_MATH_OP(val, "acos");
    return FLOAT_VAL(acos(val));
}

//@ Number
//: to_int
// Converts a number to an integer. Integers stay the same, floats will
// be converted to ints, with possible truncation.
// Returns:
//   Integer
Value numberToIntNative(int argCount, Value* args) {
    if (IS_INT(args[-1])) return args[-1];
    if (argCount > 0 && IS_INT(args[0])) return args[0];

    EXTRACT_MATH_OP(val, "to_int");

    if (isnan(val) || isinf(val)) return NIL_VAL;
    if (val < (double)INT64_MIN || val > (double)INT64_MAX) return NIL_VAL;

    return INT_VAL((int64_t)trunc(val));
}

//@ Math
//: to_fixed
// Get value as a string, rounded to some decimal places
// Requires:
//   Number: val
//   Integer: decimals
// Returns:
//   String

//@ Number
//: to_fixed
// Get value as a string, rounded to some decimal places
// Requires:
//   Integer: decimals
// Returns:
//   String
Value numberToFixedNative(int argCount, Value* args) {
    double val;
    int decimals = 0;

#define EXTRACT_DECIMALS(v) \
    if (IS_INT(v)) { \
        decimals = (int)AS_INT(v); \
    } else if (IS_FLOAT(v) && isExactInteger(AS_FLOAT(v))) { \
        decimals = (int)AS_FLOAT(v); \
    } else { \
        TYPE_ERROR("to_fixed() decimals argument must be a number."); \
        return NIL_VAL; \
    }

    if (IS_NUMERIC(args[-1])) {
        val = AS_NUMERIC(args[-1]);

        if (argCount >= 1) {
            EXTRACT_DECIMALS(args[0]);
        }
    } else {
        if (argCount < 1) {
            ARG_ERROR("to_fixed() expects at least 1 argument when called statically.");
            return NIL_VAL;
        }

        Value target = args[0];
        if (!IS_NUMERIC(target)) {
            TYPE_ERROR("to_fixed() target must be numeric.");
            return NIL_VAL;
        }
        val = AS_NUMERIC(target);

        if (argCount >= 2) {
            EXTRACT_DECIMALS(args[1]);
        }
    }

#undef EXTRACT_DECIMALS

    if (decimals < 0) decimals = 0;
    if (decimals > 20) decimals = 20;

    char buffer[128];
    int len = snprintf(buffer, sizeof(buffer), "%.*f", decimals, val);

    if (len < 0 || len >= (int)sizeof(buffer)) {
        return NIL_VAL;
    }

    return OBJ_VAL(copyString(buffer, len));
}

//@ Number
//: to_string
// Converts a number to a string
// Returns:
//   String
Value numberToStringNative(int argCount, Value* args) {
    Value target = NIL_VAL;
    bool isInstanceCall = false;

    if (IS_NUMERIC(args[-1])) {
        target = args[-1];
        isInstanceCall = true;
    } else {
        if (argCount < 1) {
            ARG_ERROR("to_string() expects at least 1 argument when called statically.");
            return NIL_VAL;
        }
        target = args[0];
    }

    if (!IS_NUMERIC(target)) {
        TYPE_ERROR("to_string() target must be a number.");
        return NIL_VAL;
    }

    int extraArgs = isInstanceCall ? argCount : (argCount - 1);

    if (extraArgs > 0) {
        return numberToFixedNative(argCount, args);
    }

    char buffer[128];
    int len = 0;

    if (IS_INT(target)) {
        len = snprintf(buffer, sizeof(buffer), "%" PRId64, AS_INT(target));
    } else {
        len = snprintf(buffer, sizeof(buffer), "%g", AS_FLOAT(target));
    }

    if (len < 0 || len >= (int)sizeof(buffer)) {
        return NIL_VAL;
    }

    return OBJ_VAL(copyString(buffer, len));
}

void initMathLibrary() {
    ObjClass* mathClass = defineBuiltinClass("Math", vm.objectClass, &vm.mathMetaClass, true);
    ObjClass* mathMeta = mathClass->obj.klass;

#define X(name, func) \
    defineNativeMethod(mathMeta, name, func); \
    defineNativeMethod(vm.numberClass, name, func);
    MATH_NUMBER_METHOD_LIST(X)
#undef X

#define X(name, func) \
    defineNativeMethod(mathMeta, name, func); \
    defineNativeMethod(vm.integerClass, name, func);
    MATH_INT_ONLY_METHOD_LIST(X)
#undef X

#define X(name, func) defineNativeMethod(mathMeta, name, func);
    MATH_STATIC_ONLY_METHOD_LIST(X)
#undef X

    defineNativeMethod(vm.numberClass, "to_string", numberToStringNative);
    defineNativeMethod(vm.numberClass, "to_int", numberToIntNative);
    //defineNativeMethod(vm.integerClass, "to_string", numberToStringNative);

    // or if want single source:
#define X(name, func, isDual) \
    defineNativeMethod(mathClass, name, func); \
    if (isDual) { defineNativeMethod(vm.numberClass, name, func); }
    // .. list like X("sqrt", mathSqrtNative, true)
    // ..           X("random", mathRandomNative, false)
    // then: MATH_SYSTEM_METHODS(X)
#undef X

    defineNativeClassConstant(mathClass, "PI", FLOAT_VAL(3.1415926535897932));
    defineNativeClassConstant(mathClass, "E",  FLOAT_VAL(2.7182818284590452));

    /*
    pop();
    pop();
    */
    srand((unsigned int)time(NULL));
}

#define ARRAY_METHOD_LIST(X) \
    X("push", arrayPushNative) \
    X("pop", arrayPopNative) \
    X("len", arrayLenNative) \
    X("length", arrayLenNative) \
    X("map", arrayMapNative) \
    X("dup", arrayDupNative) \
    X("is_empty", arrayIsEmptyNative) \
    X("filter", arrayFilterNative) \
    X("reduce", arrayReduceNative) \
    X("join", arrayJoinNative) \
    X("each", arrayEachNative) \
    X("find", arrayFindNative) \
    X("has", arrayHasNative) \
    X("slice", arraySliceNative) \
    X("sort", arraySortNative) \
    X("sort_slice", arraySortSliceNative) \
    X("reverse", arrayReverseNative) \
    X("flatten", arrayFlattenNative) \
    X("to_string", arrayStringNative) \
    X("first", arrayFirstNative) \
    X("rest", arrayRestNative) \
    X("index_of", arrayIndexOfNative) \
    X("find_index", arrayFindIndexNative) \
    X("delete_at", arrayDeleteAtNative) \
    X("swap_delete_at", arraySwapDeleteNative) \
    X("split", arraySplitNative)

//@ Array
//: push
// Add value to end of array
// Requires:
//   Value: val
// Returns:
//   Array
Value arrayPushNative(int argCount, Value* args) {
    if (argCount < 1) return NIL_VAL;

    ObjArray* array = AS_ARRAY(args[-1]);
    for (int i = 0; i < argCount; i++) {
        arrayAppend(array, args[i]);
    }
    return OBJ_VAL(array);
}

//@ Array
//: pop
// Remove value from end of array
// Returns:
//   Value: removed value
Value arrayPopNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);

    if (array->count == 0) {
        return NIL_VAL;
    }

    Value lastValue = array->values[array->count - 1];
    array->count--;
    array->values[array->count] = NIL_VAL;
    return lastValue;
}

//@ Array
//: length
// Get length of string. This is the internal string length, not necessarily the printable string length.
// Returns:
//   Value
Value arrayLenNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);
    return INT_VAL(array->count);
}

//@ Array
//: map
// Run a callback on each element. The function should return a new value. The final result
// is a new array with new items. Callback should accept one value, which would be the current item.
// Requires:
//   Value: callback
// Returns:
//   Array
Value arrayMapNative(int argCount, Value* args) {
    if (argCount < 1 || !isCallable(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Expected a closure callback argument for map().");
        return NIL_VAL;
    }

    ObjArray* original = AS_ARRAY(args[-1]);
    Value callback = args[0];

    ObjArray* result = newArray();
    push(OBJ_VAL(result));

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    for (int i = 0; i < original->count; i++) {
        push(callback);
        push(original->values[i]);

        VM_CALLBACK_ENTER(priorFrameCount);

        //int priorFrameCount = vm.frameCount;
        if (callValue(callback, 1)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult res = run();
                VM_CALLBACK_CHECK_ERROR(res, oldExitDepth, callbackStackStart, priorFrameCount);
            }

            Value testResult = peek(0);
            arrayAppend(result, testResult);
        }

        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    VM_CALLBACK_EXIT(oldExitDepth);

    return pop();
}

//@ Array
//: dup
// Get a new copy of this array. This is a shallow copy, it only duplicates the first level elements of the array.
// Returns:
//   Array
Value arrayDupNative(int argCount, Value* args) {
    if (!IS_ARRAY(args[-1])) return NIL_VAL;

    ObjArray* original = AS_ARRAY(args[-1]);
    ObjArray* copy = duplicateArray(original);

    return OBJ_VAL(copy);
}

//@ Array
//: is_empty
// Check if array is empty.
// Returns:
//   Bool
Value arrayIsEmptyNative(int argCount, Value* args) {
    return BOOL_VAL(AS_ARRAY(args[-1])->count == 0);
}

//@ Array
//: filter
// Run a callback on each element. The function should return true or false. If true, the item will
// be included in the new array. If false, item will be excluded. Callback should accept one value,
// which would be the current item.
// Requires:
//   Value: callback
// Returns:
//   Array
Value arrayFilterNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_CLOSURE(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Expected a callback function argument for filter().");
        return NIL_VAL;
    }

    ObjArray* original = AS_ARRAY(args[-1]);
    Value callback = args[0];

    ObjArray* result = newArray();
    push(OBJ_VAL(result));

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    for (int i = 0; i < original->count; i++) {
        push(callback);
        push(original->values[i]);

        VM_CALLBACK_ENTER(priorFrameCount);

        if (callValue(callback, 1)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult res = run();
                VM_CALLBACK_CHECK_ERROR(res, oldExitDepth, callbackStackStart, priorFrameCount);
            }

            if (isTruthy(pop())) {
                arrayAppend(result, original->values[i]);
            }
        }

        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    VM_CALLBACK_EXIT(oldExitDepth);

    return pop();
}

//@ Array
//: reduce
// Run a callback on each element. The function should return a new value, dependent on current
// value of acc and the current element.
// Requires:
//   Value: acc
//   Value: callback
// Returns:
//   Value
Value arrayReduceNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);
    Value callback = NIL_VAL;
    Value acc = NIL_VAL;
    int startindex = 0;

    if (argCount == 1) {
        // case A: [1,2,3].reduce(callback)
        if (!IS_CLOSURE(args[0])) {
            TYPE_ERROR("reduce() with 1 argument expects a callback function.");
            return NIL_VAL;
        }

        if (array->count == 0) {
            return FLOAT_VAL(0);
            //runtimeError("Cannot reuduce an empty array with no initial value.");
            //return NIL_VAL;
        }
        callback = args[0];
        acc = array->values[0];
        startindex = 1;
    } else if (argCount >= 2) {
        // case B: [1,2,3].reduce(initialValue, callback)
        if (!IS_CLOSURE(args[1])) {
            TYPE_ERROR("reduce() with 2 arguments expecats a callback function as the second argument.");
            return NIL_VAL;
        }
        acc = args[0];
        callback = args[1];
        startindex = 0;
    } else {
        ARG_ERROR("reduce() expects at least 1 argument (callback).");
        return NIL_VAL;
    }

    push(acc);

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    for (int i = startindex; i < array->count; i++) {
        push(callback);

        push(callbackStackStart[-1]);
        push(array->values[i]);

        VM_CALLBACK_ENTER(priorFrameCount);

        if (callValue(callback, 2)) {
            if (vm.frameCount > priorFrameCount ) {
                InterpretResult res = run();
                VM_CALLBACK_CHECK_ERROR(res, oldExitDepth, callbackStackStart, priorFrameCount);
            }

            callbackStackStart[-1] = peek(0);
        }

        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    VM_CALLBACK_EXIT(oldExitDepth);

    return pop();
}

//@ Array
//: join
// Combine array elements into a string. Array elements should be either a string, or something
// that could be converted to a string. Items will be joined with sep between them.
// Requires:
//   String: sep
// Returns:
//   String
Value arrayJoinNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "join() expects 1 string argument (separator).");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    ObjString* sep = AS_STRING(args[0]);

    if (array->count == 0) return OBJ_VAL(copyString("", 0));

    int capacity = 32;
    int length = 0;
    char* buffer = ALLOCATE(char, capacity);

    for (int i = 0; i < array->count; i++) {
        Value item = array->values[i];

        Value converted = valueToString(item);
        if (!IS_STRING(converted)) {
            FREE_ARRAY(char, buffer, capacity);
            return NIL_VAL;
        }
        ObjString* s = AS_STRING(converted);
        push(OBJ_VAL(s));

        int sepLen = (i < array->count - 1) ? sep->length : 0;
        int neededCapacity = length + s->length + sepLen + 1;

        if (neededCapacity > capacity) {
            int oldCapacity = capacity;
            capacity = neededCapacity * 2;
            buffer = GROW_ARRAY(char, buffer, oldCapacity, capacity);
        }

        memcpy(buffer + length, s->chars, s->length);
        length += s->length;

        pop();

        if (sepLen > 0) {
            memcpy(buffer + length, sep->chars, sepLen);
            length += sepLen;
        }
    }

    buffer = GROW_ARRAY(char, buffer, capacity, length + 1);
    buffer[length] = '\0';

    ObjString* result = takeString(buffer, length);

    return OBJ_VAL(result);
}

//@ Array
//: each
// Runs callback on each element of array. Returns current array so operations can be chained.
// Mainly used for side effects.
// Requires:
//   Value: callback
// Returns:
//   Array
Value arrayEachNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_CLOSURE(args[0])) return NIL_VAL;

    ObjArray* array = AS_ARRAY(args[-1]);
    push(OBJ_VAL(array));
    ObjClosure* callback = AS_CLOSURE(args[0]);

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    for (int i = 0; i < array->count; i++) {
        push(args[0]);
        push(array->values[i]);

        VM_CALLBACK_ENTER(priorFrameCount);

        if (vmCall(callback, 1)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult state = run();
                VM_CALLBACK_CHECK_ERROR(state, oldExitDepth, callbackStackStart, priorFrameCount);
            }
        }

        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    VM_CALLBACK_EXIT(oldExitDepth);
    return pop();
}

//@ Array
//: swap_delete_at
// Delete item at index by swapping with last item. Does not maintain order.
// Requires:
//   Number: index
// Returns:
//   Value: deleted item
Value arraySwapDeleteNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("Expected an index number to delete.");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    Value indexVal = args[0];
    int64_t index;

    if (IS_INT(indexVal)) {
        index = AS_INT(indexVal);
    } else if (IS_FLOAT(indexVal) && isExactInteger(AS_FLOAT(indexVal))) {
        index = (int64_t)AS_FLOAT(indexVal);
    } else {
        TYPE_ERROR("swap_delete() index must be an integer.");
        return NIL_VAL;
    }

    if (index < 0 || index >= array->count) {
        runtimeError("swap_delete() index out of bounds.");
        return NIL_VAL;
    }

    Value removed = array->values[index];

    // move last element into the deleted slot
    array->values[index] = array->values[array->count - 1];
    array->count--;

    return removed;
}

//@ Array
//: delete_at
// Delete an array item at index. Moves everything after up one item.
// Requires:
//   Integer: pos
// Returns:
//   Array
Value arrayDeleteAtNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("Expected an index number to delete.");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    Value indexVal = args[0];
    int64_t index;

    if (IS_INT(indexVal)) {
        index = AS_INT(indexVal);
    } else if (IS_FLOAT(indexVal) && isExactInteger(AS_FLOAT(indexVal))) {
        index = (int64_t)AS_FLOAT(indexVal);
    } else {
        TYPE_ERROR("delete_at() index must be an integer.");
        return NIL_VAL;
    }

    if (index < 0 || index >= array->count) {
        runtimeError("delete_at() index out of bounds.");
        return NIL_VAL;
    }

    Value removed = array->values[index];

    int numToMove = array->count - index - 1;
    if (numToMove > 0) {
        memmove(&array->values[index],
                &array->values[index + 1],
                sizeof(Value) * numToMove);
    }

    array->count--;
    return removed;
}

//@ Array
//: index_of
// Gets index of an element of array.
// Requires:
//   Value: target
// Returns:
//   Integer
Value arrayIndexOfNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("Expected a value to search for.");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    Value target = args[0];

    for (int i = 0; i < array->count; i++) {
        if (valuesEqual(array->values[i], target)) {
            return INT_VAL(i);
        }
    }

    return INT_VAL(-1);
}

//@ Array
//: find_index
// Find the index of an item satisfying a predicate. Callback should return true or false
// based on whether the item satisfies it.  Returns index of first entry that matches.
// Requires:
//   Value: callback
// Returns:
//   Integer: index
Value arrayFindIndexNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_CLOSURE(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Expected a closure callback argument for find_index().");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    ObjClosure* callback = AS_CLOSURE(args[0]);

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    for (int i = 0; i < array->count; i++) {
        push(OBJ_VAL(callback));
        push(array->values[i]);

        VM_CALLBACK_ENTER(priorFrameCount);

        if (vmCall(callback, 1)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult state = run();
                VM_CALLBACK_CHECK_ERROR(state, oldExitDepth, callbackStackStart, priorFrameCount);
            }

            Value result = pop();

            if (isTruthy(result)) {
                VM_CALLBACK_RESET_STACK(callbackStackStart);
                VM_CALLBACK_EXIT(oldExitDepth);
                return INT_VAL(i);
            }
        }
        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    VM_CALLBACK_EXIT(oldExitDepth);
    return INT_VAL(-1);
}

//@ Array
//: find
// Find the first item satisfying a predicate. Callback should return true or false
// based on whether the item satisfies it.
// Requires:
//   Value: callback
// Returns:
//   Value
Value arrayFindNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_CLOSURE(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Expected a closure callback argument for find().");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    ObjClosure* callback = AS_CLOSURE(args[0]);

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    for (int i = 0; i < array->count; i++) {
        push(OBJ_VAL(callback));
        push(array->values[i]);

        VM_CALLBACK_ENTER(priorFrameCount);

        if (vmCall(callback, 1)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult state = run();
                VM_CALLBACK_CHECK_ERROR(state, oldExitDepth, callbackStackStart, priorFrameCount);
            }

            Value result = pop();

            if (isTruthy(result)) {
                VM_CALLBACK_RESET_STACK(callbackStackStart);
                VM_CALLBACK_EXIT(oldExitDepth);
                return array->values[i];
            }
        }
        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    VM_CALLBACK_EXIT(oldExitDepth);
    return NIL_VAL;
}

//@ Array
//: has
// Checks if array has a value.
// Requires:
//   Value: val
// Returns:
//   Bool
Value arrayHasNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("Expected 1 argument for has().");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    Value target = args[0];

    for (int i = 0; i < array->count; i++) {
        if (valuesEqual(array->values[i], target)) {
            return BOOL_VAL(true);
        }
    }
    return BOOL_VAL(false);
}

//@ Array
//: slice
// Gets a substring of a string.
// Requires:
//   Integer: startoffset
//   Integer: endoffset
// Returns:
//   String
Value arraySliceNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);
    int64_t count = (int64_t)array->count;

    int64_t start = 0;
    int64_t end = count;

#define EXTRACT_INDEX(val, outIdx) \
    if (IS_INT(val)) { \
        outIdx = AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        outIdx = (int64_t)AS_FLOAT(val); \
    } else { \
        TYPE_ERROR("slice() index must be an integer."); \
        return NIL_VAL; \
    }

    if (argCount >= 1) {
        EXTRACT_INDEX(args[0], start);
    }

    if (argCount >= 2) {
        EXTRACT_INDEX(args[1], end);
    }

#undef EXTRACT_INDEX

    if (start < 0) start += count;
    if (start < 0) start = 0;
    if (start > count) start = count;

    if (end < 0) end += count;
    if (end < 0) end = 0;
    if (end > count) end = count;

    ObjArray* result = newArray();
    push(OBJ_VAL(result));

    if (end > start) {
        for (int i = start; i < end; i++) {
            arrayAppend(result, array->values[i]);
        }
    }

    return pop();
}

static int defaultSortComparator(const void* a, const void* b) {
    Value valA = *(Value*)a;
    Value valB = *(Value*)b;

    if (IS_NUMERIC(valA) && IS_NUMERIC(valB)) {
        if (IS_INT(valA) && IS_INT(valB)) {
            int64_t ia = AS_INT(valA);
            int64_t ib = AS_INT(valB);
            return (ia > ib) - (ia < ib);
        }

        double da = AS_NUMERIC(valA);
        double db = AS_NUMERIC(valB);

        if (isnan(da) || isnan(db)) {
            if (isnan(da) && isnan(db)) return 0;
            return isnan(da) ? 1 : -1;
        }
        return (da > db) - (da < db);
    }

    if (IS_STRING(valA) && IS_STRING(valB)) {
        return compareStrings(AS_STRING(valA), AS_STRING(valB));
    }

    if (IS_BOOL(valA) && IS_BOOL(valB)) {
        return (int)AS_BOOL(valA) - (int)AS_BOOL(valB);
    }

    // probably not useful
    return (int)valA.type - (int)valB.type;

}

static int loxSortComparator(const void* a, const void* b, void* userdata) {
    ObjClosure* callback = (ObjClosure*)userdata;
    Value valA = *(Value*)a;
    Value valB = *(Value*)b;

    // The callback threw past its own frame and the unwinder has already
    // installed a handler in an outer frame. qsort cannot be aborted, so leave
    // the stack alone and treat the remaining comparisons as equal.
    if (vm.exceptionThrown) return 0;

    Value* comparisonStackBase = vm.stackTop;

    push(OBJ_VAL(callback));
    push(valA);
    push(valB);

    //Value* stackStart = vm.stackTop;
    int oldExitDepth = vm.nativeExitDepth;
    vm.nativeExitDepth = vm.frameCount;

    int resultCmp = 0;

    if (vmCall(callback, 2)) {
        InterpretResult state = run();
        if (state == INTERPRET_OK && !vm.exceptionThrown) {
            Value result = pop();

            if (IS_INT(result)) {
                int64_t val = AS_INT(result);
                resultCmp = (val > 0) - (val < 0);
            } else if (IS_FLOAT(result)) {
                double val = AS_FLOAT(result);
                resultCmp = (val > 0) - (val < 0);
            } else if (IS_BOOL(result)) {
                resultCmp = AS_BOOL(result) ? -1 : 1;
            }
        }
    }

    if (vm.exceptionThrown) {
        // Preserve the stack state produced by the unwinder; the pending
        // handler runs once the native call returns.
        vm.nativeExitDepth = oldExitDepth;
        return 0;
    }

    vm.stackTop = comparisonStackBase;
    vm.nativeExitDepth = oldExitDepth;
    return resultCmp;
    //return 0;
}

//@ Array
//: sort
// Sort array. If a callback is provided, will sort based on the callback.
// Callback requires two arguments that are compared to each other, returning
// -1, 0, -1 for less than, equal, or more than. This sorts in place. To get a new
// array, duplicate it first.
// Requires:
//   Value: callback
// Returns:
//   Array
Value arraySortNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);
    if (array->count < 2) return args[-1];

    if (argCount >= 1 && IS_CLOSURE(args[0])) {
        qsort_r(array->values, array->count, sizeof(Value),
                loxSortComparator, AS_CLOSURE(args[0]));
    } else {
        // default sort
        qsort(array->values, array->count, sizeof(Value),
                defaultSortComparator);
    }
    return args[-1];
}

//@ Array
//: sort_slice
// Sorts a slice of an array. This is not the same as slice(x,y).sort(), as that
// would create a new array.  This sorts a portion of the current array. Same
// requirements as sort().
// Requires:
//   Integer: startoffset
//   Integer: endoffset
//   Value: callback
// Returns:
//   Array
Value arraySortSliceNative(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("sort_slice() expects start and end index arguments.");
        return NIL_VAL;
    }

    ObjArray* array = AS_ARRAY(args[-1]);
    if (array->count < 2) return args[-1];
    
    int64_t start, end;

    if (IS_INT(args[0])) {
        start = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        start = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("sort_slice() start index must be an integer.");
        return NIL_VAL;
    }

    if (IS_INT(args[1])) {
        end = AS_INT(args[1]);
    } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
        end = (int64_t)AS_FLOAT(args[1]);
    } else {
        TYPE_ERROR("sort_slice() end index must be an integer.");
        return NIL_VAL;
    }
    if (start < 0 || end > array->count || start > end) {
        return args[-1];
    }

    Value* sliceStart = &array->values[start];
    int count = (int)(end - start);

    if (count < 2) return args[-1];

    if (argCount >= 3 && IS_CLOSURE(args[2])) {
        qsort_r(sliceStart, count, sizeof(Value),
                loxSortComparator, AS_CLOSURE(args[2]));
    } else {
        qsort(sliceStart, count, sizeof(Value),
                defaultSortComparator);
    }
    return args[-1];
}

//@ Array
//: reverse
// Reverses an array in place.
// Returns:
//   Array
Value arrayReverseNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);
    if (array->count < 2) return args[-1];

    int left = 0;
    int right = array->count - 1;

    while (left < right) {
        Value temp = array->values[left];
        array->values[left] = array->values[right];
        array->values[right] = temp;
        left++;
        right--;
    }
    return args[-1];
}

#define MAX_FLATTEN_DEPTH 256

static bool flattenDeepHelper(ObjArray* result, ObjArray* current,
                              ObjArray** ancestors, int depth) {
    if (depth >= MAX_FLATTEN_DEPTH) return false;

    for (int i = 0; i < depth; i++) {
        if (ancestors[i] == current) return false;
    }
    ancestors[depth] = current;

    for (int i = 0; i < current->count; i++) {
        Value item = current->values[i];

        if (IS_ARRAY(item)) {
            if (!flattenDeepHelper(result, AS_ARRAY(item), ancestors, depth + 1)) {
                return false;
            }
        } else {
            arrayAppend(result, item);
        }
    }
    return true;
}

//@ Array
//: flatten
// Recursively flattens an array to make it 1-dimensional
// Returns:
//   Array
Value arrayFlattenNative(int argCount, Value* args) {
    ObjArray* source = AS_ARRAY(args[-1]);
    ObjArray* result = newArray();
    push(OBJ_VAL(result));

    ObjArray* ancestors[MAX_FLATTEN_DEPTH];
    if (!flattenDeepHelper(result, source, ancestors, 0)) {
        pop();
        runtimeError("Cannot flatten a cyclic or too deeply nested array.");
        return NIL_VAL;
    }
    return pop();
}

//@ Array
//: to_string
// Convert an array to string of bytes. All items must be an integer. Floats must be an exact integer.
// Integers more than 255 will be truncated.
// Returns:
//   String
Value arrayStringNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);
    int count = array->count;

    if (count == 0) {
        return OBJ_VAL(copyString("", 0));
    }

    uint8_t* buffer = ALLOCATE(uint8_t, count);

    for (int i = 0; i < count; i++) {
        Value v = array->values[i];
        int64_t byteVal;

        if (IS_INT(v)) {
            byteVal = AS_INT(v);
        } else if (IS_FLOAT(v)) {
            double dbl = AS_FLOAT(v);
            if (!isExactInteger(dbl)) {
                FREE_ARRAY(uint8_t, buffer, count);
                TYPE_ERROR("Byte value at index %d must be an integer.", i);
                return NIL_VAL;
            }
            byteVal = (int64_t)dbl;
        } else {
            FREE_ARRAY(uint8_t, buffer, count);
            TYPE_ERROR("Array contains non-numeric element at index %d.", i);
            return NIL_VAL;
        }

        if (byteVal < 0 || byteVal > 255) {
            FREE_ARRAY(uint8_t, buffer, count);
            runtimeError("Byte value %" PRId64 " out of range (0-255) at index %d.", byteVal, i);
            return NIL_VAL;
        }
        buffer[i] = (uint8_t)byteVal;
    }

    ObjString* string = copyString((const char*)buffer, count);
    FREE_ARRAY(uint8_t, buffer, count);

    return OBJ_VAL(string);
}

//@ Array
//: first
// Get first item of an array
// Returns:
//   Value
Value arrayFirstNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);

    if (array->count == 0)
        return NIL_VAL;

    return array->values[0];
}

//@ Array
//: rest
// Gets all items after the first as a new array
// Returns:
//   Array
Value arrayRestNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);
    ObjArray* rest = newArray();

    push(OBJ_VAL(rest));

    for (int i = 1; i < array->count; i++) {
        arrayAppend(rest, array->values[i]);
    }

    pop();
    return OBJ_VAL(rest);
}

//@ Array
//: split
// Divide an array into first and rest. Combination of .first and .rest.
// Returns:
//   Array
Value arraySplitNative(int argCount, Value* args) {
    ObjArray* array = AS_ARRAY(args[-1]);

    Value head = (array->count > 0) ? array->values[0] : NIL_VAL;

    ObjArray* rest = newArray();
    push(OBJ_VAL(rest));

    for (int i = 1; i < array->count; i++) {
        arrayAppend(rest, array->values[i]);
    }

    ObjArray* result = newArray();
    push(OBJ_VAL(result));

    arrayAppend(result, head);
    arrayAppend(result, OBJ_VAL(rest));

    pop();
    pop();

    return OBJ_VAL(result);
}

void debugPrintArrayMethods() {
#define X(name, func) printf(" -- Array.%s()\n", name);

    printf("Registered Array Methods:\n");
    ARRAY_METHOD_LIST(X)
#undef X
}

//@ Array
// Array native type. An array holds a list of values. Can be created with [] or
// Array(). Can be initialized with a values in the initializer: [1,2,3,4] or
// Array(1,2,3,4). Also can be filled with a specific value: [0; 256].
// An array is a specific size; you can't access an index that doesn't exist.
// You can extend an array using .push().
Value arrayNativeConstructor(int argCount, Value* args) {
    ObjArray* array = newArray();

    if (argCount > 0) {
        array->values = ALLOCATE(Value, argCount);
        array->capacity = argCount;
        array->count = argCount;

        for (int i = 0; i < argCount; i++) {
            array->values[i] = args[i];
        }
    }

    return OBJ_VAL(array);
}

Value arrayClassCallHandler(int argCount, Value* args) {
    if (argCount == 0) {
        return OBJ_VAL(newArray());
    }

    if (argCount == 1 && IS_ARRAY(args[0])) {
        return OBJ_VAL(duplicateArray(AS_ARRAY(args[0])));
    }

    ObjArray* array = newArray();
    push(OBJ_VAL(array));

    Value* entries = ALLOCATE(Value, argCount);
    array->values = entries;
    array->capacity = argCount;
    array->count = argCount;

    memcpy(array->values, args, sizeof(Value) * argCount);

    return pop();
}

void initArrayClass() {
    vm.arrayClass = defineBuiltinClass("Array", vm.objectClass, &vm.arrayMetaClass, true);
    vm.arrayClass->callHandler = arrayClassCallHandler;

#define X(name, func) defineNativeMethod(vm.arrayClass, name, func);
    ARRAY_METHOD_LIST(X)
#undef X
}

//@ Result
// Result type.  Evaluates to true if ok. If true, value can be accessed with .val, or .unwrap().
// If false, error message can be accessed with .err.
// Requires:
//   Bool: ok
// Optional:
//   Value: okval
//   Value: errval
Value resultNativeConstructor(int argCount, Value* args) {
    if (argCount < 1 || argCount > 3) {
        ARG_ERROR("Result() rexpects 1 to 3 arguments, got %d.", argCount);
        return NIL_VAL;
    }

    bool isOk = IS_BOOL(args[0]) ? AS_BOOL(args[0]) : !IS_NIL(args[0]);
    Value val = (argCount > 1) ? args[1] : NIL_VAL;
    Value err = NIL_VAL;

    if (argCount == 3) {
        err = args[2];
    } else if (!isOk && argCount == 2) {
        err = val;
        val = NIL_VAL;
    }

    return createResult(val, err, isOk);
}

//@ Result
//: unwrap
// Get ok value of result. If not ok, causes a runtime error.
// Returns:
//   Value: okval
Value resultUnwrapNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);
    if (instance->obj.klass != vm.resultClass) {
        TYPE_ERROR("Method unwrap() expected a Result instance.");
        return NIL_VAL;
    }

    Value okVal = NIL_VAL;
    tableGet(&instance->fields, vm.okString, &okVal);

    if (isFalsey(okVal)) {
        Value errVal = NIL_VAL;
        tableGet(&instance->fields, vm.errString, &errVal);

        if (IS_STRING(errVal)) {
            runtimeError("Tried to unwrap an error Result: %s", AS_CSTRING(errVal));
            return errorResult("Tried to unwrap an error Result: %s", AS_CSTRING(errVal));
        } else {
            runtimeError("Tried to unwrap an error Result.");
            return errorResult("Panic: Tried to unwrap an error Result.");
        }
        return NIL_VAL;
    }

    Value successVal = NIL_VAL;
    tableGet(&instance->fields, vm.valString, &successVal);

    return successVal;
}

//@ Array
//: unwrap_or
// If ok, get okval, otherwise return default value.
// Requires:
//   Value: default
Value resultUnwrapOrNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);
    if (instance->obj.klass != vm.resultClass) {
        TYPE_ERROR("Method unwrap_or() expected a Result instance.");
        return NIL_VAL;
    }

    Value okVal = NIL_VAL;
    tableGet(&instance->fields, vm.okString, &okVal);

    if (isTruthy(okVal)) {
        Value successVal = NIL_VAL;
        tableGet(&instance->fields, vm.valString, &successVal);
        return successVal;
    }

    return args[0];
}

//@ Option
// Option type. Variant of Result type. is_some() means a value is present,
// otherwise nil.
// Optional:
//   Value: val
Value optionNativeConstructor(int argCount, Value* args) {
    if (argCount > 1) {
        ARG_ERROR("Option() expects at most 1 argument, got %d", argCount);
        return NIL_VAL;
    }

    ObjInstance* instance = newInstance(vm.optionClass);
    push(OBJ_VAL(instance));

    // If an argument is provided and is not nil, it's Some(val), otherwise None.
    Value rawVal = (argCount == 1) ? args[0] : NIL_VAL;
    bool isSome = !IS_NIL(rawVal);

    tableSet(&instance->fields, vm.isSomeString, BOOL_VAL(isSome));
    tableSet(&instance->fields, vm.valString, isSome ? rawVal : NIL_VAL);

    pop();
    return OBJ_VAL(instance);
}

//@ Option
//: unwrap
// Get ok value, or error.
// Returns:
//   Value
Value optionUnwrapNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);

    Value is_some = NIL_VAL;
    tableGet(&instance->fields, vm.isSomeString, &is_some);

    if (isFalsey(is_some)) {
        runtimeError("Attempted to unwrap a 'None' Option.");
        return NIL_VAL;
    }

    Value val = NIL_VAL;
    tableGet(&instance->fields, vm.valString, &val);
    return val;
}

//@ Option
//: unwrap_or
// Get ok value, or return default.
// Requires:
//   Value: default
// Returns:
//   Value
Value optionUnwrapOrNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("unwrap_or() requires a default value.");
        return NIL_VAL;
    }

    ObjInstance* instance = AS_INSTANCE(args[-1]);

    Value is_some = NIL_VAL;
    tableGet(&instance->fields, vm.isSomeString, &is_some);

    if (isTruthy(is_some)) {
        Value val = NIL_VAL;
        tableGet(&instance->fields, vm.valString, &val);
        return val;
    }
    return args[0];
}

//@ Option
//: is_some
// Check if is Some
// Returns:
//   Bool
Value optionIssomeNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);

    Value is_some = NIL_VAL;
    tableGet(&instance->fields, vm.isSomeString, &is_some);

    return BOOL_VAL(isTruthy(is_some));
}

//@ Option
//: is_none
// Check if is None
// Returns:
//   Bool
Value optionIsnoneNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);

    Value is_some = NIL_VAL;
    tableGet(&instance->fields, vm.isSomeString, &is_some);

    return BOOL_VAL(isFalsey(is_some));
}

void initResultAndOptionClass() {
    vm.resultClass = defineBuiltinClass("Result", vm.objectClass, &vm.resultMetaClass, true);
    vm.resultClass->superclass = vm.objectClass;
    vm.resultClass->callHandler = resultNativeConstructor;

    //tableSet(&vm.globals, resultName, OBJ_VAL(vm.resultClass));
    defineNativeMethod(vm.resultClass, "unwrap", resultUnwrapNative);
    defineNativeMethod(vm.resultClass, "unwrap_or", resultUnwrapOrNative);

    vm.optionClass = defineBuiltinClass("Option", vm.objectClass, &vm.optionMetaClass, true);
    vm.optionClass->superclass = vm.objectClass;
    vm.optionClass->callHandler = optionNativeConstructor;

    //tableSet(&vm.globals, optionName, OBJ_VAL(vm.optionClass));
    defineNativeMethod(vm.optionClass, "unwrap", optionUnwrapNative);
    defineNativeMethod(vm.optionClass, "unwrap_or", optionUnwrapOrNative);
    defineNativeMethod(vm.optionClass, "is_some", optionIssomeNative);
    defineNativeMethod(vm.optionClass, "is_none", optionIsnoneNative);
}

//@ Regex
// Class to implement regex operations. Create with a regex pattern:
// var r = Regex("^\\d+");
// Can use raw string r"" to pass escape sequences.
// Requires:
//   String: pattern
Value regexNativeConstructor(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount == 1, "Regex constructor expects a pattern string.");
        return NIL_VAL;
    }

    if (!IS_CLASS(args[-1])) {
        TYPE_ERROR("Constructor called on a non-class object.");
        return NIL_VAL;
    }
    ObjClass* klass = AS_CLASS(args[-1]);
    ObjString* pattern = AS_STRING(args[0]);

    int errornumber;
    PCRE2_SIZE erroroffset;

    pcre2_code* code = pcre2_compile(
            (unsigned char*)pattern->chars, PCRE2_ZERO_TERMINATED,
            0, &errornumber, &erroroffset, NULL);

    if (code == NULL) {
        runtimeError("Regex compilation failed.");
        return NIL_VAL;
    }

    RegexInternal* internal = ALLOCATE(RegexInternal, 1);
    internal->code = code;
    internal->pattern = pattern;

    ObjInstance* instance = newInstance(klass);
    instance->foreignPtr = internal;

    return OBJ_VAL(instance);
}

//@ Regex
//: test
// Test if a string matches.
// Requires:
//   String: string
// Returns:
//   Bool
Value regexTestNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "test() expects 1 string argument.");
        return NIL_VAL;
    }

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    RegexInternal* re = (RegexInternal*)instance->foreignPtr;

    if (re == NULL) {
        runtimeError("Regex not initialized.");
        return NIL_VAL;
    }

    ObjString* subject = AS_STRING(args[0]);

    pcre2_match_data* match_data = pcre2_match_data_create_from_pattern(re->code, NULL);
    int rc = pcre2_match(re->code, (unsigned char*)subject->chars, subject->length,
            0, 0, match_data, NULL);

    pcre2_match_data_free(match_data);
    return BOOL_VAL(rc >= 0);
}

//@ Regex
//: match
// Check string against regex. Get match groups
// Requires:
//   String: string
// Returns:
//   Array
Value regexMatchNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "match() expects 1 string argument.");
        return NIL_VAL;
    }

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    RegexInternal* re = (RegexInternal*)instance->foreignPtr;

    if (re == NULL) {
        runtimeError("Regex not initialized.");
        return NIL_VAL;
    }

    ObjString* subject = AS_STRING(args[0]);

    pcre2_match_data* match_data = pcre2_match_data_create_from_pattern(re->code, NULL);
    int rc = pcre2_match(re->code, (unsigned char*)subject->chars, subject->length,
            0, 0, match_data, NULL);

    if (rc < 0) {
        pcre2_match_data_free(match_data);
        return NIL_VAL;
    }

    PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(match_data);

    ObjArray* results = newArray();
    push(OBJ_VAL(results));

    for (int i = 0; i < rc; i++) {
        int start = (int)ovector[2 * i];
        int end = (int)ovector[2 * i + 1];

        if (start == -1) {
            arrayAppend(results, NIL_VAL);
        } else {
            ObjString* matchStr = copyString(subject->chars + start, end - start);
            push(OBJ_VAL(matchStr));
            arrayAppend(results, OBJ_VAL(matchStr));
            pop();
        }
    }

    pcre2_match_data_free(match_data);
    return pop();
}

//@ Regex
//: get_pattern
// Get the pattern stored in this regex.
// Returns:
//   String
Value regexGetPatternNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);

    if (instance->foreignPtr == NULL) {
        runtimeError("Regex instance not initialized.");
        return NIL_VAL;
    }

    RegexInternal* internal = (RegexInternal*)instance->foreignPtr;
    return OBJ_VAL(internal->pattern);
}

void regexDestructor(ObjInstance* inst) {
    if (inst->foreignPtr != NULL) {
        RegexInternal* re = (RegexInternal*)inst->foreignPtr;
        pcre2_code_free(re->code);
        FREE(RegexInternal, inst->foreignPtr);
        inst->foreignPtr = NULL;
    }
}

void initRegexClass() {
    vm.regexClass = defineBuiltinClass("Regex", vm.objectClass, &vm.regexMetaClass, true);

    vm.regexClass->callHandler = regexNativeConstructor;
    vm.regexClass->destructor = regexDestructor;

    defineNativeMethod(vm.regexClass, "test", regexTestNative);
    defineNativeMethod(vm.regexClass, "match", regexMatchNative);
    defineNativeMethod(vm.regexClass, "get_pattern", regexGetPatternNative);
}

int closeFileInternal(ObjInstance* inst) {
    if (inst->foreignPtr !=  NULL) {
        FILE* handle = (FILE*)inst->foreignPtr;

        bool isPipe = false;
        Value isPipeVal;

        if (tableGet(&inst->fields, vm.isPipeString, &isPipeVal) && IS_BOOL(isPipeVal)) {
            isPipe = AS_BOOL(isPipeVal);
        }

        int res = 0;

        if (isPipe) {
            res = pclose(handle);
        } else if (handle != stdout && handle != stderr && handle != stdin) {
            res = fclose(handle);
        }
        inst->foreignPtr = NULL;
        return res;
    }
    return 0;
}

void fileDestructor(ObjInstance* inst) {
    (void)closeFileInternal(inst);
}

//@ File
//: load
// Load a file as bytes into a string value.
// Requires:
//   String: filename
// Returns:
//   Result: String
Value fileLoadNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("File.load() expects a string path.");
        return NIL_VAL;
    }

    Value pathValue = NIL_VAL;
    if (IS_STRING(args[0])) {
        pathValue = args[0];
    } else if (argCount >= 2 && IS_STRING(args[1])) {
        pathValue = args[1];
    } else {
        TYPE_ERROR("File.load() expects a string path.");
        return NIL_VAL;
    }

    const char* path = AS_CSTRING(pathValue);
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        setLastError(errno, "%s", "Failed to open file.");
        return NIL_VAL;
    }

    if (fseek(file, 0L, SEEK_END) != 0) {
        fclose(file);
        setLastError(errno, "%s", "Failed to seek file stream.");
        return NIL_VAL;
    }

    long signedSize = ftell(file);
    if (signedSize < 0) {
        fclose(file);
        setLastError(errno, "%s", "Invalid file stream length or directory handle.");
        return NIL_VAL;
    }

    if (signedSize > INT_MAX) {
        fclose(file);
        runtimeError("File is too large to load into a string.");
        return NIL_VAL;
    }

    size_t fileSize = (size_t)signedSize;
    rewind(file);

    char* buffer = (char*)malloc(fileSize + 1);
    if (buffer == NULL) {
        fclose(file);
        runtimeError("Not enough memory to read file.");
        return NIL_VAL;
    }

    size_t bytesRead = fread(buffer, sizeof(char), fileSize, file);
    buffer[bytesRead] = '\0';
    fclose(file);

    Value result = OBJ_VAL(copyString(buffer, (int)bytesRead));
    free(buffer);

    return result;
}

//@ File
//: save
// Save string buffer to a file. Overwrites any previous content.
// Requires:
//   String: pathname
//   String: contents
// Returns:
//   Result: Bool
Value fileSaveNative(int argCount, Value* args) {
    if (argCount < 2 || !IS_STRING(args[0]) || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "File.save() expects (path, content).");
        return NIL_VAL;
    }

    const char* path = AS_CSTRING(args[0]);
    ObjString* content = AS_STRING(args[1]);

    FILE* file = fopen(path, "wb");
    if (file == NULL) return errorResult("%s", "Unable to open file.");

    size_t bytesWritten = fwrite(content->chars, sizeof(char), content->length, file);
    fclose(file);

    if (bytesWritten < (size_t)content->length) {
        return errorResult("%s", "Failed to write complete binary payload.");
    }

    return okResult(BOOL_VAL(true));
}

//@ File
//: exists
// Checks if a path exists
// Requires:
//   String: pathname
// Returns:
//   Bool
Value fileExistsNative(int argCount, Value* args) {
    if (argCount < 1) return BOOL_VAL(false);

    Value pathValue = NIL_VAL;
    if (IS_STRING(args[0])) {
        pathValue = args[0];
    } else if (argCount >= 2 && IS_STRING(args[1])) {
        pathValue = args[1];
    } else {
        return BOOL_VAL(false);
    }

    const char* path = AS_CSTRING(pathValue);
    if (access(path, F_OK) == 0) {
        return BOOL_VAL(true);
    }
    return BOOL_VAL(false);
}

//@ File
//: open
// Opens a file for reading or writing. STDOUT, STDERR, STDIN are special case names
// for stdout, stderr, stdin.
// Requires:
//   String: pathname
// Optional:
//   String: mode
// Returns:
//   Result: handle
Value fileOpenNative(int argCount, Value* args) {
    if (!IS_CLASS(args[-1])) {
        TYPE_ERROR("File.open() must be called as a class method.");
        return NIL_VAL;
    }
    ObjClass* fileClass = AS_CLASS(args[-1]);

    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "File.open() expects at least a path string.");
        return NIL_VAL;
    }

    const char* path = AS_CSTRING(args[0]);
    const char* mode = "r";

    if (argCount >= 2 && IS_STRING(args[1])) {
        mode = AS_CSTRING(args[1]);
    }

    FILE* handle = NULL;

    if (strcmp(path, "STDOUT") == 0) {
        handle = stdout;
        mode = "w";
    } else if (strcmp(path, "STDERR") == 0) {
        handle = stderr;
        mode = "w";
    } else if (strcmp(path, "STDIN") == 0) {
        handle = stdin;
        mode = "r";
    } else {
        handle = fopen(path, mode);
    }

    if (handle == NULL) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to open file '%s': %s", path, strerror(errsv));
    }

    ObjInstance* fileInst = newInstance(fileClass);
    push(OBJ_VAL(fileInst));

    fileInst->foreignPtr = handle;

    Value result = okResult(OBJ_VAL(fileInst));

    pop();

    return result;
}

//@ File
//: read
// Read data from a file
// Optional:
//   Integer: len
// Returns:
//   Result: bytes
Value fileReadNative(int argCount, Value* args) {
    ObjInstance* inst = AS_INSTANCE(args[-1]);
    FILE* handle = (FILE*)inst->foreignPtr;
    if (!handle) return errorResult("%s", "No open file handle found.");

    int length = -1;

    if (argCount >= 1) {
        Value lenVal = args[0];
        if (IS_INT(lenVal)) {
            length = AS_INT(lenVal);
        } else if (IS_FLOAT(lenVal) && isExactInteger(AS_FLOAT(lenVal))) {
            length = (int64_t)AS_FLOAT(lenVal);
        } else {
            return errorResult("%s", "Read length must be an integer.");
        }
        if (length < 0) {
            return errorResult("%s", "Read length cannot be negative.");
        }
    } else {
        long currentPos = ftell(handle);
        if (currentPos < 0) {
            return errorResult("%s", "Cannot read unbounded stream (unseekable pipe or stdin).");
        }

        if (fseek(handle, 0L, SEEK_END) != 0) {
            return errorResult("%s", "Cannot seek file stream.");
        }

        long endPos = ftell(handle);
        if (endPos < 0) {
            return errorResult("%s", "Cannot determine stream end size.");
        }

        if (fseek(handle, currentPos, SEEK_SET) != 0) {
            return errorResult("%s", "Failed to restore stream cursor position.");
        }

        length = (int64_t)(endPos - currentPos);
    }

    if (length == 0) {
        return okResult(OBJ_VAL(copyString("", 0)));
    }

    char* buffer = (char*)malloc(length + 1);
    if (buffer == NULL) {
        return errorResult("%s", "Could not allocate read buffer.");
    }

    size_t bytesRead = fread(buffer, 1, length, handle);

    if (bytesRead == 0) {
        free(buffer);
        if (ferror(handle)) {
            return errorResult("%s", "Error reading data from file descriptor.");
        }
        return errorResult("%s", "EOF");
    }

    ObjString* resultString = copyString(buffer, (int)bytesRead);
    free(buffer);

    push(OBJ_VAL(resultString));

    Value finalResult = okResult(OBJ_VAL(resultString));

    pop();

    return finalResult;
}

//@ File
//: readline
// Read a line
// Returns:
//   Result: line
Value fileReadlineNative(int argCount, Value* args) {
    ObjInstance* inst = AS_INSTANCE(args[-1]);
    FILE* handle = (FILE*)inst->foreignPtr;
    if (!handle) return errorResult("%s", "No open file handle found.");

    size_t capacity = 128;
    size_t length = 0;
    char* buffer = (char*)malloc(capacity);

    if (buffer == NULL) {
        return errorResult("%s", "Could not allocate readline buffer.");
    }

    int c;
    while ((c = fgetc(handle)) != EOF) {
        // grow b uffer if needed (leaving room for null terminator)
        if (length + 1 >= capacity) {
            capacity = capacity < 1024 ? capacity * 2: capacity + 1024;
            char *newBuff = (char*)realloc(buffer, capacity);
            if (newBuff == NULL) {
                free(buffer);
                return errorResult("%s", "Out of memory while reading line.");
            }
            buffer = newBuff;
        }

        buffer[length++] = (char)c;
        if (c == '\n') {
            break;
        }
    }

    if (length == 0 && c == EOF) {
        free(buffer);
        return errorResult("EOF");
    }

    buffer[length] = '\0';

    ObjString* lineString = copyString(buffer, (int)length);
    free(buffer);

    push(OBJ_VAL(lineString));
    Value finalResult = okResult(OBJ_VAL(lineString));
    pop();

    return finalResult;
}

//@ File
//: write
// Writes data to a file. Takes a string, and writes the length of the string. The
// string is a byte buffer, not a printable string, so everything is written, it does
// not stop at \0.
// Requires:
//   String: content
// Returns:
//   Result: byteswritten
Value fileWriteNative(int argCount, Value* args) {
    ObjInstance* inst = AS_INSTANCE(args[-1]);
    FILE* handle = (FILE*)inst->foreignPtr;

    if (handle == NULL) {
        return errorResult("%s", "Cannot write to a closed file descriptor.");
    }

    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "File.write() expects 1 string argument (data).");
        return NIL_VAL;
    }

    ObjString* str = AS_STRING(args[0]);

    if (str->length == 0) {
        return okResult(INT_VAL(0));
    }

    size_t written = fwrite(str->chars, 1, str->length, handle);

    if (written < (size_t)str->length) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to write all data. wrote %zu of %d bytes; %s",
                written, str->length, strerror(errsv));
    }

    return okResult(INT_VAL(written));
}

//@ File
//: close
// Close a file handle
// Returns:
//   Result: closeresult
Value fileCloseNative(int argCount, Value* args) {
    ObjInstance* inst = AS_INSTANCE(args[-1]);
    int res = closeFileInternal(inst);
    return okResult(INT_VAL(res));
}

//@ File
//: seek
// Seek to a location in a file.
// Requires:
//   Integer: offset
// Returns:
//   Result: seekresult
Value fileSeekNative(int argCount, Value* args) {
    ObjInstance* inst = AS_INSTANCE(args[-1]);
    FILE* handle = (FILE*)inst->foreignPtr;

    if (!handle) {
        return errorResult("%s", "Cannot seek within a closed file descriptor.");
    }

    if (argCount < 1) {
        ARG_ERROR("File.seek() requires at least 1 argument (offset).");
        return NIL_VAL;
    }

    long offset = (long)AS_INT(args[0]);
    int whence = SEEK_SET;

#define EXTRACT_LONG(val, outVal, errMessage) \
    if (IS_INT(val)) { \
        outVal = (long)AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        outVal = (long)AS_FLOAT(val); \
    } else { \
        runtimeError(errMessage); \
        return NIL_VAL; \
    }

    EXTRACT_LONG(args[0], offset, "File.seek() offset argument must be an integer.");


    if (argCount == 2) {
        long whenceVal = 0;
        EXTRACT_LONG(args[1], whenceVal, "File.seek() whence argument must be an integer.");
        whence = (int)whenceVal;
    }
#undef EXTRACT_LONG

    if (fseek(handle, offset, whence) != 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to seek stream position: %s", strerror(errsv));
    }

    return okResult(NIL_VAL);
}

//@ File
//: tell
// Get current position in file.
// Returns:
//   Result: position
Value fileTellNative(int argCount, Value* args) {
    ObjInstance* inst = AS_INSTANCE(args[-1]);
    FILE* handle = (FILE*)inst->foreignPtr;

    if (!handle) {
        return errorResult("%s", "Cannot query position of a closed file descriptor.");
    }

    long position = ftell(handle);
    if (position == -1L) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to query stream position: %s", strerror(errsv));
    }

    return okResult(INT_VAL((int64_t)position));
}

//@ File
//: stderr
// Gets stderr file handle
// Returns:
//   File: stderr
Value fileStderrNative(int argCount, Value* args) {
    if (!IS_CLASS(args[-1])) {
        TYPE_ERROR("File.stderr() must be called as a class method.");
        return NIL_VAL;
    }
    ObjClass* fileClass = AS_CLASS(args[-1]);
    ObjInstance* instance = newInstance(fileClass);
    instance->foreignPtr = stderr;
    return OBJ_VAL(instance);
}

//@ File
//: flush
// Flushes buffered data to disk.
// Returns:
//   Result
Value fileFlushNative(int argCount, Value* args) {
    if (!IS_INSTANCE(args[-1])) {
        TYPE_ERROR("File.flush() must be called on a File instance.");
        return NIL_VAL;
    }

    ObjInstance* inst = AS_INSTANCE(args[-1]);
    FILE* handle = (FILE*)inst->foreignPtr;

    if (!handle) {
        return errorResult("%s", "Cannot flush a closed file descriptor.");
    }

    if (fflush(handle) == EOF) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to flush stream: %s", strerror(errsv));
    }

    return okResult(NIL_VAL);
}

//@ File
//: copy
// Copy file from src to dest
// Requires:
//   String: src
//   String: dest
// Returns:
//   Result: byteswritten
Value fileCopyNative(int argCount, Value* args) {
    if (argCount < 2 || !IS_STRING(args[0]) || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "File.copy() requires source and destination path strings.");
        return NIL_VAL;
    }

    const char* srcPath = AS_CSTRING(args[0]);
    const char* destPath = AS_CSTRING(args[1]);

    int srcFd = open(srcPath, O_RDONLY);
    if (srcFd < 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to open source file: %s", strerror(errsv));
    }

    struct stat statBuf;
    if (fstat(srcFd, &statBuf) < 0) {
        int errsv = errno;
        close(srcFd);
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to stat source file: %s", strerror(errsv));
    }

    mode_t mode = statBuf.st_mode & 07777;

    int destFd = open(destPath, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (destFd < 0) {
        int errsv = errno;
        close(srcFd);
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to open destination file: %s", strerror(errsv));
    }

    off_t offset = 0;
    ssize_t totalSent = 0;
    off_t sizeRemaining = statBuf.st_size;

    while (sizeRemaining > 0) {
        size_t sendChunk = (sizeRemaining > 0x7ffff000) ? 0x7ffff000 : (size_t)sizeRemaining;
        ssize_t sent = sendfile(destFd, srcFd, &offset, sendChunk);

        if (sent < 0) {
            if (errno == EINTR) continue;

            int errsv = errno;
            close(srcFd);
            close(destFd);
            setLastError(errsv, "%s", strerror(errsv));
            return errorResult("Failed to copy data via sendfile: %s", strerror(errsv));
        }

        if (sent == 0) break;
        totalSent += sent;
        sizeRemaining -= sent;
    }

    close(srcFd);
    close(destFd);

    return okResult(INT_VAL((int64_t)totalSent));
}

//@ File
//: chmod
// Change mode of file
// Requires:
//   String: pathname
//   String: mode
// Returns:
//   Result
Value fileChmodNative(int argCount, Value* args) {
    if (argCount < 2) {
        return errorResult("%s", "File.chmod() requires 2 arguments: (path, mode).");
    }

    if (!IS_STRING(args[0])) {
        return errorResult("%s", "File.chmod() path argument must be a string.");
    }

    const char* path = AS_CSTRING(args[0]);
    Value modeVal = args[1];
    mode_t mode = 0;
    
    if (IS_INT(modeVal)) {
        mode = (mode_t)AS_INT(modeVal);
    } else if (IS_FLOAT(modeVal) && isExactInteger(AS_FLOAT(modeVal))) {
        mode = (mode_t)AS_FLOAT(modeVal);
    } else {
        return errorResult("%s", "File.chmod() mode argument must be an integer (e.g., 0644).");
    }

    if (chmod(path, mode) != 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to change permissions for '%s': %s", path, strerror(errsv));
    }

    return okResult(NIL_VAL);
}

//@ File
//: chown
// Change owner/group of file.
// Requires:
//   String: pathname
//   Integer: uid
//   Integer: gid
// Returns:
//   Result
Value fileChownNative(int argCount, Value* args) {
    if (argCount < 3) {
        return errorResult("%s", "File.chown() requires 3 arguments: (path, uid, gid).");
    }

    if (!IS_STRING(args[0])) {
        return errorResult("%s", "File.chown() path argument must be a string.");
    }

    const char* path = AS_CSTRING(args[0]);
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;

#define EXTRACT_ID(val, outId, name) \
    if (IS_INT(val)) { \
        outId = (typeof(outId))AS_INT(val); \
    } else if (IS_FLOAT(val) && isExactInteger(AS_FLOAT(val))) { \
        outId = (typeof(outId))AS_FLOAT(val); \
    } else {  \
        return errorResult("%s", "File.chown() " name " argument must be an integer."); \
    }

    EXTRACT_ID(args[1], uid, "uid");
    EXTRACT_ID(args[2], gid, "gid");

#undef EXTRACT_ID

    if (chown(path, uid, gid) != 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to change ownership for '%s': %s", path, strerror(errsv));
    }

    return okResult(NIL_VAL);
}

//@ File
//: unlink
// Remove a file link. If it is the last link, the file is deleted.
// Requires:
//   String: pathname
// Returns:
//   Bool
Value fileUnlinkNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        return BOOL_VAL(false);
    }

    const char* path = AS_CSTRING(args[0]);

    if (remove(path) == 0) {
        return BOOL_VAL(true);
    }
    return BOOL_VAL(false);
}

//@ File
//: rename
// Rename a file.
// Requires:
//   String: pathname
// Returns:
//   Bool
Value fileRenameNative(int argCount, Value* args) {
    if (argCount != 2 || !IS_STRING(args[0]) || !IS_STRING(args[1])) {
        return BOOL_VAL(false);
    }

    const char* oldPath = AS_CSTRING(args[0]);
    const char* newPath = AS_CSTRING(args[1]);

    if (rename(oldPath, newPath) == 0) {
        return BOOL_VAL(true);
    }

    return BOOL_VAL(false);
}

//@ File
// File library. Set of functions for reading, writing, and managing files.
// Most return a Result instance, which evaluates to true if the result is ok,
// or false if it had an error.
void initFileLibrary() {
    /*
    ObjString* fileName = copyString("File", 4);
    push(OBJ_VAL(fileName));
    ObjClass* fileClass = newClass(fileName);
    push(OBJ_VAL(fileClass));
    fileClass->destructor = fileDestructor;
    */
    ObjClass* fileClass = defineBuiltinClass("File", vm.objectClass, NULL, true);
    ObjClass* fileMeta = fileClass->obj.klass;

    fileClass->destructor = fileDestructor;

    defineNativeMethod(fileMeta, "open", fileOpenNative);
    defineNativeMethod(fileMeta, "exists", fileExistsNative);
    defineNativeMethod(fileMeta, "load", fileLoadNative);
    defineNativeMethod(fileMeta, "save", fileSaveNative);
    defineNativeMethod(fileMeta, "copy", fileCopyNative);
    defineNativeMethod(fileMeta, "chmod", fileChmodNative);
    defineNativeMethod(fileMeta, "chown", fileChownNative);
    defineNativeMethod(fileMeta, "unlink", fileUnlinkNative);
    defineNativeMethod(fileMeta, "rename", fileRenameNative);

    defineNativeMethod(fileClass, "read", fileReadNative);
    defineNativeMethod(fileClass, "readline", fileReadlineNative);
    defineNativeMethod(fileClass, "write", fileWriteNative);
    defineNativeMethod(fileClass, "close", fileCloseNative);
    defineNativeMethod(fileClass, "seek", fileSeekNative);
    defineNativeMethod(fileClass, "tell", fileTellNative);
    defineNativeMethod(fileClass, "flush", fileFlushNative);
    defineNativeMethod(fileClass, "stderr", fileStderrNative);

    //tableSet(&vm.globals, fileName, OBJ_VAL(fileClass));

    defineClassConstant(fileClass, "SEEK_SET", INT_VAL(SEEK_SET));
    defineClassConstant(fileClass, "SEEK_CUR", INT_VAL(SEEK_CUR));
    defineClassConstant(fileClass, "SEEK_END", INT_VAL(SEEK_END));

    //popn(2);

}

#ifdef _WIN32
#include <direct.h>
#define mkdir(path, mode) _mkdir(path)
#else
#include <sys/stat.h>
#endif

//@ Dir
//: mkdir
// Standard mkdir method. Default mode is 0755 if not specified.
// Requires:
//   String: path
// Optional:
//   Integer: mode
// Returns:
//   Bool
Value dirMkdirNative(int argCount, Value* args) {
    if (!IS_CLASS(args[-1])) {
        TYPE_ERROR("Dir.mkdir() must be called as a class method.");
        return NIL_VAL;
    }

    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Dir.mkdir() expects a path string as the first argument.");
        return NIL_VAL;
    }

    int mode = 0755;

    if (argCount > 1) {
        Value modeVal = args[1];
        if (IS_INT(modeVal)) {
            mode = (mode_t)AS_INT(modeVal);
        } else if (IS_FLOAT(modeVal) && isExactInteger(AS_FLOAT(modeVal))) {
            mode = (mode_t)AS_FLOAT(modeVal);
        } else {
            TYPE_ERROR("Dir.mkdir() mode argument must be an integer.");
            return NIL_VAL;
        }
    }

    const char* path = AS_CSTRING(args[0]);

    if (mkdir(path, mode) == 0) {
        return BOOL_VAL(true);
    }

    int errsv = errno;
    setLastError(errsv, "%s", strerror(errsv));
    return BOOL_VAL(false);
}

//@ Dir
//: list
// Get list of files in directory. Default "." (current directory) if omitted.
// Optional:
//   String: directory
// Returns:
//   Result: filelist
Value dirListNative(int argCount, Value* args) {
    const char* path = ".";

    if (argCount >= 1) {
        if (IS_STRING(args[0])) {
            path = AS_CSTRING(args[0]);
        } else if (argCount >= 2 && IS_STRING(args[1])) {
            path = AS_CSTRING(args[1]);
        } else {
            TYPE_ERROR("Dir.list() expects a directory path string.");
            return NIL_VAL;
        }
    }

    DIR* dir = opendir(path);

    if (dir == NULL) {
        return errorResult("%s", "Unable to open directory.");
    }

    ObjArray *fileList = newArray();
    push(OBJ_VAL(fileList));

    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        ObjString* name = copyString(entry->d_name, (int)strlen(entry->d_name));
        push(OBJ_VAL(name));
        arrayAppend(fileList, OBJ_VAL(name));
        pop();
    }

    closedir(dir);

    Value result = okResult(OBJ_VAL(fileList));

    pop();

    return result;
}

//@ Dir
//: chdir
// Changes current directory. If passed a callback, will change the directory,
// execute the callback, then return to previous directory.
// Requires:
//   String: pathname
// Optional:
//   Value: callback
// Returns:
//   Bool
Value dirChdirNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Dir.chdir() expects a path string.");
        return NIL_VAL;
    }

    const char* newPath = AS_CSTRING(args[0]);

    char oldCwd[1024];
    if (getcwd(oldCwd, sizeof(oldCwd)) == NULL) {
        runtimeError("Could not get current working directory.");
        return NIL_VAL;
    }

    if (chdir(newPath) != 0) {
        runtimeError("Could not change directory to '%s'.", newPath);
        return NIL_VAL;
    }

    if (argCount < 2 || !IS_CLOSURE(args[1])) {
        return NIL_VAL;
    }

    Value closure = args[1];

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);
    push(closure);
    VM_CALLBACK_ENTER(priorFrameCount);

    if (callValue(closure, 0)) {
        if (vm.frameCount > priorFrameCount) {
            InterpretResult res = run();

            if (res != INTERPRET_OK || vm.exceptionThrown) {
                chdir(oldCwd);
                VM_CALLBACK_CHECK_ERROR(res, oldExitDepth, callbackStackStart, priorFrameCount);
            }
        }
    }

    VM_CALLBACK_EXIT(oldExitDepth);

    chdir(oldCwd);

    return NIL_VAL;
}

#ifdef _WIN32
#include <direct.h>
#define getcwd _getcwd
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

//@ Dir
//: getcwd
// Get the current directory.
// Alias: pwd
// Returns:
//   String
Value dirGetcwdNative(int argCount, Value* args) {
    char buffer[PATH_MAX];

    if (getcwd(buffer, sizeof(buffer)) != NULL) {
        return OBJ_VAL(copyString(buffer, (int)strlen(buffer)));
    }

    setLastError(errno, "Could not retrieve current working directory.");
    runtimeError("Could not retrieve current working directory.");
    return NIL_VAL;
}

//@ Dir
//: rmdir
// Attempts to remove a directory. Will fail if directory is not empty. Sets global variable
// errno to error code.
// Requires:
//   String: pathname
// Returns:
//   Nil
Value dirRmdirNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Dir.rmdir() expects a path string.");
        return NIL_VAL;
    }
    const char* path = AS_CSTRING(args[0]);
    if (rmdir(path) != 0) {
        setLastError(errno, "rmdir('%s') failed: %s", path, strerror(errno));
        runtimeError("Could not remove directory '%s'", path);
        return NIL_VAL;
    }
    return NIL_VAL;
}

//@ Dir
//: exists
// Checks if path exists and is a directory
// Requires:
//   String: pathname
// Returns:
//   Bool
Value dirExistsNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Dir.exists() expects a path string.");
        return NIL_VAL;
    }
    const char* path = AS_CSTRING(args[0]);
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        return BOOL_VAL(true);
    }
    return BOOL_VAL(false);
}

//@ Dir
//: home
// Gets home directory of current user. Returns $HOME if set, otherwise /.
// Returns:
//   String
Value dirHomeNative(int argCount, Value* args) {
    const char* home = getenv("HOME");
#ifdef _WIN32
    if (!home) home = getenv("USERPROFILE");
#endif
    if (!home) home = "/";
    return OBJ_VAL(copyString(home, (int)strlen(home)));
} 

//@ Dir
//: tempdir
// Gets the currently set temp directory, where files created by mktemp would
// be created. Returns the first environment variable set in the following
// order: TMPDIR, TMP, TEMP, or /tmp if none set.
// Returns:
//   String
Value dirTmpdirNative(int argCount, Value* args) {
    const char* tmp = getenv("TMPDIR");
    if (!tmp) tmp = getenv("TMP");
    if (!tmp) tmp = getenv("TEMP");
    if (!tmp) tmp = "/tmp";
    return OBJ_VAL(copyString(tmp, (int)strlen(tmp)));
}

//@ Dir
//: mktemp
// Creates a temp directory based on a template.
// Requires:
//   String: template
// Returns:
//   Result: String
Value dirMkdtempNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Dir.mkdtemp() expects a template path string ending in 'XXXXXX'.");
        return NIL_VAL;
    }

    const char* tmpl_in = AS_CSTRING(args[0]);
    size_t len = strlen(tmpl_in);

    char* tmpl = malloc(len + 1);
    if (tmpl == NULL) {
        runtimeError("Dir.mkdtemp() out of memory.");
        return errorResult("mkdtemp: out of memory");
    }
    strcpy(tmpl, tmpl_in);

    if (mkdtemp(tmpl) == NULL) {
        setLastError(errno, "mkdtemp('%s') failed; %s", tmpl_in, strerror(errno));
        runtimeError("mkdtemp('%s') failed: %s", tmpl_in, strerror(errno));
        free(tmpl);
        return errorResult("mkdtemp('%s') failed: %s", tmpl_in, strerror(errno));
    }

    Value result = OBJ_VAL(copyString(tmpl, (int)strlen(tmpl)));
    free(tmpl);
    return okResult(result);
}

//@ Dir
//: each
// Run a callback on each file in a directory. Returns nothing as the callback
// is run for its side effects.
// Requires:
//   String: pathname
//   Value: callback
// Returns:
//   Nil
Value dirEachNative(int argCount, Value* args) {
    if (argCount < 2 || !IS_STRING(args[0]) || !IS_CLOSURE(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "Dir.each() expects (path, callback).");
        return NIL_VAL;
    }

    const char* path = AS_CSTRING(args[0]);
    Value callback = args[1];

    DIR* dir = opendir(path);
    if (dir == NULL) {
        setLastError(errno, "Dir.each('%s') failed: %s", path, strerror(errno));
        runtimeError("Dir.each('%s') failed: %s", path, strerror(errno));
        return NIL_VAL;
    }

    struct dirent* entry;

    VM_CALLBACK_INIT(oldExitDepth, callbackStackStart);

    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        Value entryStr = OBJ_VAL(copyString(entry->d_name, (int)strlen(entry->d_name)));

        push(callback);
        push(entryStr);

        VM_CALLBACK_ENTER(priorFrameCount);

        if (callValue(callback, 1)) {
            if (vm.frameCount > priorFrameCount) {
                InterpretResult res = run();

                if (res != INTERPRET_OK || vm.exceptionThrown) {
                    closedir(dir);
                    VM_CALLBACK_CHECK_ERROR(res, oldExitDepth, callbackStackStart, priorFrameCount);
                }

            }
        }
        VM_CALLBACK_RESET_STACK(callbackStackStart);
    }

    closedir(dir);
    VM_CALLBACK_EXIT(oldExitDepth);
    return NIL_VAL;
}

#include <glob.h>

//@ Dir
//: glob
// Get files in the current directory matching a shell glob.
// Requires:
//   String: pattern
Value dirGlobNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Dir.glob() expects a pattern string.");
        return NIL_VAL;
    }

    const char* pattern = AS_CSTRING(args[0]);
    glob_t results;

    int res = glob(pattern, GLOB_TILDE, NULL, &results);

    ObjArray* array = newArray();
    push(OBJ_VAL(array));

    if (res == 0) {
        for (size_t i = 0; i < results.gl_pathc; i++) {
            Value pathVal = OBJ_VAL(copyString(results.gl_pathv[i], (int)strlen(results.gl_pathv[i])));
            push(pathVal);
            arrayAppend(array, pathVal);
            pop();
        }
        globfree(&results);
    } else if (res == GLOB_NOMATCH) {
        globfree(&results);
    } else {
        globfree(&results);
        pop();
        runtimeError("glob('%s') failed.", pattern);
        return NIL_VAL;
    }

    pop();
    return OBJ_VAL(array);
}

//@ Dir
//: isempty
// Check if a directory is empty
// Requires:
//   String: pathname
// Returns:
//   Bool
Value dirIsemptyNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Dir.isempty() expects a path string.");
        return NIL_VAL;
    }

    const char* path = AS_CSTRING(args[0]);
    DIR* dir = opendir(path);

    if (dir == NULL) {
        setLastError(errno, "Dir.isempty('%s') failed: %s", path, strerror(errno));
        runtimeError("Dir.isempty('%s') failed: %s", path, strerror(errno));
        return NIL_VAL;
    }

    struct dirent* entry;
    bool empty = true;

    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        empty = false;
        break;
    }

    closedir(dir);
    return BOOL_VAL(empty);
}

//@ Dir
//: basename
// Get the basename of a path, that is the far right portion of a path string, the last
// component. Could be a file or a directory.
// Requires:
//   String: pathname
// Returns:
//   String
Value dirBasenameNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount == 1, "Dir.basename() expects a path string.");
        return NIL_VAL;
    }

    ObjString* pathStr = AS_STRING(args[0]);

    char* buffer = strdup(pathStr->chars);
    char* result = basename(buffer);

    Value ret = OBJ_VAL(copyString(result, (int)strlen(result)));
    free(buffer);
    return ret;
}

//@ Dir
//: dirname
// Get the dirname of a path. Nearly always a directory, will be the second to last
// component of a path string.
// Requires:
//   String: pathname
// Returns:
//   String
Value dirDirnameNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount == 1, "Dir.dirname() expects a path string.");
        return NIL_VAL;
    }

    ObjString* pathStr = AS_STRING(args[0]);

    char* buffer = strdup(pathStr->chars);
    char* result = dirname(buffer);

    Value ret = OBJ_VAL(copyString(result, (int)strlen(result)));
    free(buffer);
    return ret;
}

//@ Dir
//: isdir
// Checks if a path is a directory.
// Requires:
//   String: pathname
// Returns:
//   Bool
Value dirIsdirNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount == 1, "Dir.isdir() expects a path string.");
        return NIL_VAL;
    }
    const char* pathStr = AS_CSTRING(args[0]);

    struct stat st;
    if (stat(pathStr, &st) != 0) {
        return BOOL_VAL(false);
    }
    return BOOL_VAL(S_ISDIR(st.st_mode));
}

//@ Dir
//: realpath
// Gets the canonicalized real path name, expanding all symbolic links and resolves references
// like ./../..
// Requires:
//   String: pathname
// Returns:
//   String
Value dirRealpathNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount == 1, "Dir.realpath() expects a path string.");
        return NIL_VAL;
    }

    const char* path = AS_CSTRING(args[0]);
    char resolved_path[PATH_MAX];

    if (realpath(path, resolved_path) != NULL) {
        return OBJ_VAL(copyString(resolved_path, (int)strlen(resolved_path)));
    }

    return NIL_VAL;
}

//@ Dir
// Collection of methods dealing with directories.
void initDirLibrary(){
    ObjClass* dirClass = defineBuiltinClass("Dir", vm.objectClass, NULL, true);
    ObjClass* dirMeta = dirClass->obj.klass;

    defineNativeMethod(dirMeta, "list", dirListNative);
    defineNativeMethod(dirMeta, "mkdir", dirMkdirNative);
    defineNativeMethod(dirMeta, "chdir", dirChdirNative);
    defineNativeMethod(dirMeta, "getcwd", dirGetcwdNative);
    defineNativeMethod(dirMeta, "pwd", dirGetcwdNative);
    defineNativeMethod(dirMeta, "rmdir", dirRmdirNative);
    defineNativeMethod(dirMeta, "exists", dirExistsNative);
    defineNativeMethod(dirMeta, "home", dirHomeNative);
    defineNativeMethod(dirMeta, "tempdir", dirTmpdirNative);
    defineNativeMethod(dirMeta, "tmpdir", dirTmpdirNative);
    defineNativeMethod(dirMeta, "mktemp", dirMkdtempNative);
    defineNativeMethod(dirMeta, "each", dirEachNative);
    defineNativeMethod(dirMeta, "glob", dirGlobNative);
    defineNativeMethod(dirMeta, "isempty", dirIsemptyNative);
    defineNativeMethod(dirMeta, "realpath", dirRealpathNative);
    defineNativeMethod(dirMeta, "basename", dirBasenameNative);
    defineNativeMethod(dirMeta, "dirname", dirDirnameNative);
    defineNativeMethod(dirMeta, "isdir", dirIsdirNative);
}

//@ Process
//: run
// Run a process, waiting for it to finish. Only captures exit code. Any output
// is lost unless redirected to a file. If output is needed to process, capture()
// may be better.
// Requires:
//   String: command
// Returns:
//   Integer
Value processRunStatic(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Process.run() requires a string command argument.");
        return NIL_VAL;
    }

    const char* command = AS_CSTRING(args[0]);

    fflush(NULL);

    pid_t pid = fork();
    if (pid < 0) {
        int errsv = errno;
        return errorResult("Failed to execute shell command: %s", strerror(errsv));
    }

    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", command, (char*)NULL);
        _exit(127);
    }

    int status = 0;
    pid_t reaped;
    for (;;) {
        reaped = waitpid(pid, &status, WNOHANG);
        if (reaped > 0) break;
        if (reaped < 0) {
            if (errno == EINTR) continue;
            break;
        }
        sleepMsWithEvents(SLOX_EVENT_SLICE_MS);
    }

    if (reaped < 0) {
        int errsv = errno;
        return errorResult("Failed to execute shell command: %s", strerror(errsv));
    }

    int exitCode = 0;
#ifdef WEXITSTATUS
    if (WIFEXITED(status)) {
        exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        exitCode = 128 + WTERMSIG(status);
    }
#else
    exitCode = status;
#endif

    if (exitCode != 0) {
        return errorResult("Command exited with code %d", exitCode);
    }

    return okResult(INT_VAL(0));
}

//@ Process
//: capture
// Run a process from a shell, capturing stdout.
// Requires:
//   String: command
// Returns:
//   Result: String
Value processCaptureStatic(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Process.execute() requires a string command argument.");
        return NIL_VAL;
    }

    const char* command = AS_CSTRING(args[0]);
    FILE* fp = popen(command, "r");
    if (fp == NULL) {
        int errsv = errno;
        return errorResult("Failed to spawn process stream: %s", strerror(errsv));
    }

    size_t capacity = 4096;
    size_t length = 0;
    char* buffer = ALLOCATE(char, capacity);
    int fd = fileno(fp);

    for (;;) {
        if (length + 4096 >= capacity) {
            size_t oldCapacity = capacity;
            capacity = GROW_CAPACITY(oldCapacity);
            buffer = GROW_ARRAY(char, buffer, oldCapacity, capacity);
        }

        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int ready = pollWithEvents(&pfd, 1, -1);
        if (ready < 0) break;

        ssize_t n = read(fd, buffer + length, capacity - length - 1);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) break;
        length += (size_t)n;
    }

    int status = pclose(fp);
    if (status == -1) {
        FREE_ARRAY(char, buffer, capacity);
        return errorResult("Process failed to terminate cleanly.");
    }

    size_t exactSize = length + 1;
    buffer = GROW_ARRAY(char, buffer, capacity, exactSize);
    buffer[length] = '\0';

    ObjString* outputString = takeString(buffer, (int)length);
    return okResult(OBJ_VAL(outputString));
}

//@ Process
//: fork
// Spawn a new process, returns pid as a result.
// Requires:
//   String: processname
// Returns:
//   Result: pid
Value processForkStatic(int argCount, Value* args) {
    fflush(NULL);

    pid_t pid = fork();

    if (pid < 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        runtimeError("fork() failed: %s", strerror(errsv));
        return errorResult("Failed to fork process: %s", strerror(errsv));
    }

    return okResult(INT_VAL((int64_t)pid));
}

char* valueToCString(Value val) {
    if (IS_STRING(val)) {
        return strdup(AS_CSTRING(val));
    } else if (IS_INT(val)) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "%" PRId64, AS_INT(val));
        return strdup(buffer);
    } else if (IS_FLOAT(val)) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "%g", AS_FLOAT(val));
        return strdup(buffer);
    } else if (IS_BOOL(val)) {
        return strdup(AS_BOOL(val) ? "true" : "false");
    } else if (IS_NIL(val)) {
        return strdup("nil");
    }
    return strdup("object");
}

//@ Process
//: exec
// Replace current process with a new one, passing arguments. Only returns if it failed.
// Requires:
//   String: processname
// Optional:
//   Array: args
//   Map: env
// Returns:
//   Nil
Value processExecStatic(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "exec() expects a string path as the first argument.");
        return NIL_VAL;
    }

    const char* path = AS_CSTRING(args[0]);

    ObjArray* argsArray = NULL;
    if (argCount >= 2 && !IS_NIL(args[1])) {
        if (!IS_ARRAY(args[1])) {
            TYPE_ERROR("Second argument to exec() must be an Array or nil.");
            return NIL_VAL;
        }
        argsArray = AS_ARRAY(args[1]);
    }

    int arrayCount = argsArray ? argsArray->count : 0;

    char** argv = malloc((arrayCount + 2) * sizeof(char*));
    if (argv == NULL) {
        runtimeError("Out of memory converting arguments for exec.");
        return NIL_VAL;
    }

    argv[0] = strdup(path);

    for (int i = 0; i < arrayCount; i++) {
        argv[i + 1] = valueToCString(argsArray->values[i]);
    }
    argv[arrayCount + 1] = NULL;

    if (argCount >= 3 && !IS_NIL(args[2])) {
        if (!IS_MAP(args[2])) {
            for (int i = 0; i <= arrayCount; i++) {
                free(argv[i]);
            }
            free(argv);
            TYPE_ERROR("exec() third argument must be a Map or nil.");
            return NIL_VAL;
        }

        ObjMap* envMap = AS_MAP(args[2]);
        for (int i = 0; i < envMap->items.capacity; i++) {
            Entry2* entry = &envMap->items.entries[i];

            if (!IS_NIL(entry->key)) {
                char* valStr = valueToCString(entry->value);
                char* keyStr = valueToCString(entry->key);
                setenv(keyStr, valStr, 1);
                free(valStr);
                free(keyStr);
            }
        }
    }

    execvp(path, argv);

    int errsv = errno;
    for (int i = 0; i <= arrayCount; i++) {
        free(argv[i]);
    }
    free(argv);

    setLastError(errsv, "%s", strerror(errsv));
    runtimeError("exec() failed: %s", strerror(errsv));

    return NIL_VAL;
}

//@ Process:
//: pid
// Get current pid
// Returns:
//   Integer
Value processPidStatic(int argCount, Value* args) {
    return INT_VAL((int64_t)getpid());
}

//@ Process
//: wait
// Wait on a process to exit
// Requires:
//   Integer: pid
// Returns:
//   Result: exitcode
Value processWaitStatic(int argCount, Value* args) {
    pid_t targetPid = -1;

    if (argCount > 0) {
        Value pidVal = args[0];
        if (IS_INT(pidVal)) {
            targetPid = (pid_t)AS_INT(pidVal);
        } else if (IS_FLOAT(pidVal) && isExactInteger(AS_FLOAT(pidVal))) {
            targetPid = (pid_t)AS_FLOAT(pidVal);
        } else {
            return errorResult("%s", "Process.wait() argument must be a process ID number.");
        }
    }

    int status = 0;
    pid_t reapedPid;

    for (;;) {
        reapedPid = waitpid(targetPid, &status, WNOHANG);
        if (reapedPid > 0) break;
        if (reapedPid < 0) {
            if (errno == EINTR) continue;
            break;
        }
        sleepMsWithEvents(SLOX_EVENT_SLICE_MS);
    }

    if (reapedPid < 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        runtimeError("wait() failed: %s", strerror(errsv));
        return errorResult("Wait failed: %s", strerror(errsv));
    }

    int exitCode = 0;
#ifdef WEXITSTATUS
    if (WIFEXITED(status)) {
        exitCode = WEXITSTATUS(status);
    }
#endif

    return okResult(INT_VAL((int64_t)exitCode));
}

//@ Process
//: pipe
// Create a pipe for communication between processes. Returns a map, {"read": fd, "write": fd}.
// Returns:
//   Result: pipemap
Value processPipeStatic(int argCount, Value* args) {
    int fds[2];
    if (pipe(fds) < 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to allocate OS pipe: %s", strerror(errno));
    }

    ObjMap* pipeMap = newMap();
    push(OBJ_VAL(pipeMap));

    ObjString* readKey = copyString("read", 4);
    push(OBJ_VAL(readKey));
    mapSet(pipeMap, OBJ_VAL(readKey), INT_VAL((int64_t)fds[0]));
    pop();

    ObjString* writeKey = copyString("write", 5);
    push(OBJ_VAL(writeKey));
    mapSet(pipeMap, OBJ_VAL(writeKey), INT_VAL((int64_t)fds[1]));
    pop();

    pop();
    return okResult(OBJ_VAL(pipeMap));
}

//@ Process
//: read
// Read from a file descriptor. Mainly used for reading from pipes.
// Requires:
//   Integer: fd
// Returns:
//   Result: bytes
Value processReadStatic(int argCount, Value* args) {
    if (argCount < 1) {
        return errorResult("%s", "Process.read() requires a file descriptor argument.");
    }

    int fd = -1;
    Value fdVal = args[0];

    if (IS_INT(fdVal)) {
        fd = (int)AS_INT(fdVal);
    } else if (IS_FLOAT(fdVal) && isExactInteger(AS_FLOAT(fdVal))) {
        fd = (int)AS_FLOAT(fdVal);
    } else {
        return errorResult("%s", "Process.read() file descriptor must be an integer.");
    }

    size_t maxBytes = 4096;

    if (argCount >= 2) {
        Value maxVal = args[1];
        if (IS_INT(maxVal) && AS_INT(maxVal) > 0) {
            maxBytes = (size_t)AS_INT(maxVal);
        } else if (IS_FLOAT(maxVal) && isExactInteger(AS_FLOAT(maxVal)) && AS_FLOAT(maxVal) > 0) {
            maxBytes = (size_t)AS_FLOAT(maxVal);
        } else {
            return errorResult("%s", "Process.read() max bytes argument must be a positive integer.");
        }
    }

    char* buffer = ALLOCATE(char, maxBytes + 1);
    if (buffer == NULL) {
        return errorResult("%s", "Could not allocate read buffer.");
    }

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int ready = pollWithEvents(&pfd, 1, -1);
    if (ready < 0) {
        int errsv = errno;
        FREE_ARRAY(char, buffer, maxBytes + 1);
        return errorResult("Failed to read from descriptor %d: %s", fd, strerror(errsv));
    }

    ssize_t bytesRead = read(fd, buffer, maxBytes);

    if (bytesRead < 0) {
        FREE_ARRAY(char, buffer, maxBytes + 1);
        return errorResult("Failed to read from descriptor %d: %s", fd, strerror(errno));
    }

    buffer[bytesRead] = '\0';
    buffer = GROW_ARRAY(char, buffer, maxBytes + 1, bytesRead + 1);

    ObjString* outString = takeString(buffer, bytesRead);
    return okResult(OBJ_VAL(outString));
}

//@ Process
//: close
// Close a process descriptor. Mainly used for pipes.
// Requires:
//   Integer: fd
// Returns:
//   Result
Value processCloseStatic(int argCount, Value* args) {
    if (argCount < 1) {
        return errorResult("%s", "Process.close() requires a numeric descriptor.");
    }

    int fd = -1;
    Value fdVal = args[0];

    if (IS_INT(fdVal)) {
        fd = (int)AS_INT(fdVal);
    } else if (IS_FLOAT(fdVal) && isExactInteger(AS_FLOAT(fdVal))) {
        fd = (int)AS_FLOAT(fdVal);
    } else {
        return errorResult("%s", "Process.close() file descriptor must be an integer.");
    }

    if (close(fd) != 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to close file descriptor %d: %s", fd, strerror(errsv));
    }

    return okResult(NIL_VAL);
}

//@ Process
//: signal
// Send a signal to a process
// Requires:
//   Integer: fd
// Returns:
//   Bool
Value processSignalStatic(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("Process.signal() expects (pid, signal).");
        return NIL_VAL;
    }

    int offset = (IS_INT(args[0]) ||
            (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0])))) ? 0 : 1;

    if (argCount < offset + 2) {
        ARG_ERROR("Process.signal() expects (pid, signal).");
        return NIL_VAL;
    }

    Value pidVal = args[offset];
    Value sigVal = args[offset + 1];
    pid_t pid = 0;
    int sig = 0;

    if (IS_INT(pidVal)) {
        pid = (pid_t)AS_INT(pidVal);
    } else if (IS_FLOAT(pidVal) && isExactInteger(AS_FLOAT(pidVal))) {
        pid = (pid_t)AS_FLOAT(pidVal);
    } else {
        TYPE_ERROR("Process.signal() pid argument must be an integer.");
        return NIL_VAL;
    }

    if (IS_INT(sigVal)) {
        sig = (int)AS_INT(sigVal);
    } else if (IS_FLOAT(sigVal) && isExactInteger(AS_FLOAT(sigVal))) {
        sig = (int)AS_FLOAT(sigVal);
    } else {
        TYPE_ERROR("Process.signal() signal argument must be an integer.");
        return NIL_VAL;
    }

    if (kill(pid, sig) == 0) {
        return BOOL_VAL(true);
    }

    int errsv = errno;
    setLastError(errsv, "%s", strerror(errsv));
    return BOOL_VAL(false);
}

//@ Process
//: write
// Send data to a file descriptor. Mainly used for pipes.
// Requires:
//   Integer: fd
//   String: message
// Returns:
//   Result: byteswritten
Value processWriteStatic(int argCount, Value* args) {
    if (argCount < 2 || (!IS_INT(args[0]) && !IS_FLOAT(args[0])) || !IS_STRING(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "Process.write() requires a numeric descriptor and a string message.");
        return NIL_VAL;
    }

    int fd = -1;
    Value fdVal = args[0];

    if (IS_INT(fdVal)) {
        fd = (int)AS_INT(fdVal);
    } else if (IS_FLOAT(fdVal) && isExactInteger(AS_FLOAT(fdVal))) {
        fd = (int)AS_FLOAT(fdVal);
    } else {
        TYPE_ERROR("Process.write() file descriptor must be an integer.");
        return NIL_VAL;
    }

    ObjString* message = AS_STRING(args[1]);

    ssize_t bytesWritten = write(fd, message->chars, message->length);
    if (bytesWritten < 0) {
        int errsv = errno;
        setLastError(errsv, "%s", strerror(errsv));
        return errorResult("Failed to write to stream: %s", strerror(errsv));
    }

    return okResult(INT_VAL((int64_t)bytesWritten));
}

//@ Process
//: popen
// Open a process with a pipe. The pipe is one-way, either reading from process, or writing to process,
// specified by second argument, either "r" or "w", default read. Returns a File instance
// Requires:
//   String: command
// Returns:
//   File
Value processPopenStatic(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Process.popen() requires a command.");
        return NIL_VAL;
    }

    const char* cmd = AS_CSTRING(args[0]);
    const char* mode = (argCount > 1 && IS_STRING(args[1])) ? AS_CSTRING(args[1]) : "r";

    FILE* fp = popen(cmd, mode);
    if (fp == NULL) return NIL_VAL;

    Value fileClassVal;
    ObjString* className = copyString("File", 4);
    push(OBJ_VAL(className));

    if (!tableGet(&vm.globals, className, &fileClassVal) || !IS_CLASS(fileClassVal)) {
        pop();
        pclose(fp);
        runtimeError("Could not resolve 'File' class.");
        return NIL_VAL;
    }
    pop();

    ObjInstance* fileInstance = newInstance(AS_CLASS(fileClassVal));
    push(OBJ_VAL(fileInstance));
    fileInstance->foreignPtr = (void*)fp;

    tableSet(&fileInstance->fields, vm.isPipeString, BOOL_VAL(true));
    pop();

    return OBJ_VAL(fileInstance);
}

//@ Process
// Class for managing processes.  Includes pipes, fork/exec, system.
void initProcessClass() {
    ObjClass* processClass = defineBuiltinClass("Process", vm.objectClass, NULL, true);
    ObjClass* processMeta = processClass->obj.klass;

    defineNativeMethod(processMeta, "run", processRunStatic);
    defineNativeMethod(processMeta, "capture", processCaptureStatic);
    defineNativeMethod(processMeta, "fork", processForkStatic);
    defineNativeMethod(processMeta, "exec", processExecStatic);
    defineNativeMethod(processMeta, "pid", processPidStatic);
    defineNativeMethod(processMeta, "wait", processWaitStatic);
    defineNativeMethod(processMeta, "pipe", processPipeStatic);
    defineNativeMethod(processMeta, "read", processReadStatic);
    defineNativeMethod(processMeta, "write", processWriteStatic);
    defineNativeMethod(processMeta, "close", processCloseStatic);
    defineNativeMethod(processMeta, "popen", processPopenStatic);
    defineNativeMethod(processMeta, "signal", processSignalStatic);

    processClass->isFrozen = true;
}

typedef struct {
    uint8_t* bytes;
    int capacity;
    int count;
} ByteBuffer;

static void bufInit(ByteBuffer* buf) {
    buf->capacity = 32;
    buf->count = 0;
    buf->bytes = (uint8_t*)malloc(buf->capacity);
}

static void bufWriteByte(ByteBuffer* buf, uint8_t byte) {
    if (buf->count + 1 > buf->capacity) {
        buf->capacity = buf->capacity < 64 ? 64 : buf->capacity * 2;
        buf->bytes = (uint8_t*)realloc(buf->bytes, buf->capacity);
    }
    buf->bytes[buf->count++] = byte;
}

static void bufWriteBytes(ByteBuffer* buf, const uint8_t* src, int len) {
    if (buf->count + len > buf->capacity) {
        while (buf->count + len > buf->capacity) {
            buf->capacity = buf->capacity < 64 ? 64 : buf->capacity * 2;
        }
        buf->bytes = (uint8_t*)realloc(buf->bytes, buf->capacity);
    }
    memcpy(buf->bytes + buf->count, src, len);
    buf->count += len;
}

#define IS_INT_OR_FLOAT(v) (IS_INT(v) || IS_FLOAT(v))
//@ Struct
//: pack
// Packs a bunch of data types into a String according to a format string. Default is
// little endian mode.
// Requires:
//   String: format
//   Array: values
// Optional:
//   Bool: bigendian
// Returns:
//   String
Value structPackNative(int argCount, Value* args) {
    if (argCount < 2 || !IS_STRING(args[0]) || !IS_ARRAY(args[1])) {
        ARG_OR_TYPE_ERROR(argCount >= 2, "pack() expects format string and value array.");
        return NIL_VAL;
    }

    ObjString* fmt = AS_STRING(args[0]);
    ObjArray* array = AS_ARRAY(args[1]);

    const char* p = fmt->chars;
    bool bigend = false;

    if (*p == '>') {
        bigend = true;
        p++;
    } else if (*p == '<' || *p == '!') {
        bigend = false;
        p++;
    } else if (argCount >= 3) {
        if (!IS_BOOL(args[2])) {
            TYPE_ERROR("Struct.pack() big-endian argument must be a boolean.");
            return NIL_VAL;
        }
        bigend = AS_BOOL(args[2]);
    }

    ByteBuffer buf;
    bufInit(&buf);

    int valIndex = 0;

    while (*p != '\0') {
        if (isspace((unsigned char)*p)) {
            p++;
            continue;
        }

        int width = 0;
        bool hasWidth = false;
        while (isdigit((unsigned char)*p)) {
            width = width * 10 + (*p - '0');
            hasWidth = true;
            p++;
        }

        char type = *p;
        if (type == '\0') break;
        p++;

        if (type == 'x' || type == 'X') {
            int padLen = hasWidth ? width : 1;
            for (int i = 0; i < padLen; i++) {
                bufWriteByte(&buf, 0x00);
            }
            continue;
        }

        if (type == 's' || type == 'S') {
            if (valIndex >= array->count) {
                free(buf.bytes);
                runtimeError("Format string rqeuires more values than provided.");
                return NIL_VAL;
            }

            Value val = array->values[valIndex++];
            if (!IS_STRING(val)) {
                free(buf.bytes);
                TYPE_ERROR("Expected string value for 's' specifier.");
                return NIL_VAL;
            }

            ObjString* s = AS_STRING(val);
            int targetLen = hasWidth ? width : s->length;
            int copyLen = (s->length < targetLen) ? s->length : targetLen;

            if (copyLen > 0) {
                bufWriteBytes(&buf, (const uint8_t*)s->chars, copyLen);
            }

            for (int i = copyLen; i < targetLen; i++) {
                bufWriteByte(&buf, 0x00);
            }
            continue;
        }

        int repeatCount = hasWidth ? width : 1;

        for (int c = 0; c < repeatCount; c++) {
            if (valIndex >= array->count) {
                free(buf.bytes);
                runtimeError("Format string requires more values than provided.");
                return NIL_VAL;
            }

            Value val = array->values[valIndex++];
            if (!IS_INT_OR_FLOAT(val)) {
                free(buf.bytes);
                TYPE_ERROR("Expected numeric value for '%c' specifier.", type);
                return NIL_VAL;
            }

            uint64_t num = IS_INT(val)
                ? (uint64_t)AS_INT(val)
                : (uint64_t)(int64_t)AS_FLOAT(val);
            double real = IS_INT(val) ? (double)AS_INT(val) : AS_FLOAT(val);

            switch (type) {
                case 'b':
                case 'B':
                    {
                        bufWriteByte(&buf, (uint8_t)(num & 0xff));
                        break;
                    }
                case 'h':
                case 'H':
                    {
                        uint8_t bytes[2];
                        if (bigend) {
                            bytes[0] = (num >> 8) & 0xff;
                            bytes[1] = num & 0xff;
                        } else {
                            bytes[0] = num & 0xff;
                            bytes[1] = (num >> 8) & 0xff;
                        }
                        bufWriteBytes(&buf, bytes, 2);
                        break;
                    }
                case 'i':
                case 'I':
                    {
                        uint8_t bytes[4];
                        if (bigend) {
                            bytes[0] = (num >> 24) & 0xff;
                            bytes[1] = (num >> 16) & 0xff;
                            bytes[2] = (num >> 8) & 0xff;
                            bytes[3] = num & 0xff;
                        } else {
                            bytes[0] = num & 0xff;
                            bytes[1] = (num >> 8) & 0xff;
                            bytes[2] = (num >> 16) & 0xff;
                            bytes[3] = (num >> 24) & 0xff;
                        }
                        bufWriteBytes(&buf, bytes, 4);
                        break;
                    }
                case 'q':
                case 'Q':
                    {
                        uint8_t bytes[8];
                        if (bigend) {
                            for (int i = 7; i >= 0; i--) {
                                bytes[7 - i] = (num >> (i * 8)) & 0xff;
                            }
                        } else {
                            for (int i = 0; i < 8; i++) {
                                bytes[i] = (num >> (i * 8)) & 0xff;
                            }
                        }
                        bufWriteBytes(&buf, bytes, 8);
                        break;
                    }
                case 'f':
                    {
                        float value = (float)real;
                        uint32_t bits;
                        memcpy(&bits, &value, sizeof(bits));
                        uint8_t bytes[4];
                        if (bigend) {
                            bytes[0] = (bits >> 24) & 0xff;
                            bytes[1] = (bits >> 16) & 0xff;
                            bytes[2] = (bits >> 8) & 0xff;
                            bytes[3] = bits & 0xff;
                        } else {
                            bytes[0] = bits & 0xff;
                            bytes[1] = (bits >> 8) & 0xff;
                            bytes[2] = (bits >> 16) & 0xff;
                            bytes[3] = (bits >> 24) & 0xff;
                        }
                        bufWriteBytes(&buf, bytes, 4);
                        break;
                    }
                case 'd':
                    {
                        double value = real;
                        uint64_t bits;
                        memcpy(&bits, &value, sizeof(bits));
                        uint8_t bytes[8];
                        if (bigend) {
                            for (int i = 7; i >= 0; i--) {
                                bytes[7 - i] = (bits >> (i * 8)) & 0xff;
                            }
                        } else {
                            for (int i = 0; i < 8; i++) {
                                bytes[i] = (bits >> (i * 8)) & 0xff;
                            }
                        }
                        bufWriteBytes(&buf, bytes, 8);
                        break;
                    }
                default:
                    {
                        free(buf.bytes);
                        runtimeError("Unknown format specifier '%c'.", type);
                        return NIL_VAL;
                    }
            }
        }
    }

    if (valIndex != array->count) {
        free(buf.bytes);
        runtimeError("Value array length (%d) does not match format string specifier (%d).", array->count, valIndex);
        return NIL_VAL;
    }

    ObjString* result = copyString((const char*)buf.bytes, buf.count);
    free(buf.bytes);
    return OBJ_VAL(result);
}

//@ Struct
//: unpack
// Unpacks a string into an array based on format. x = null, s = string, b = byte,
// h = 2 bytes, i = 4 bytes, q = 8 bytes. Optional width specifier at beginning. Also can
// specify endianness with < or > at the beginning, or optional argument.
// Requires:
//   String: format
//   Array: values
// Optional:
//   Bool: bigendian
// Returns:
//   String
Value structUnpackNative(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("Struct.unpack() expects at least 2 arguments (format string, data string).");
        return NIL_VAL;
    }

    if (!IS_STRING(args[0])) {
        TYPE_ERROR("First argument to Struct.unpack() must be a format string.");
        return NIL_VAL;
    }

    if (!IS_STRING(args[1]) && !IS_BUFFER(args[1])) {
        TYPE_ERROR("Second argument to Struct.unpack() must be a data string or buffer.");
        return NIL_VAL;
    }

    const char* format = AS_CSTRING(args[0]);
    const uint8_t* buffer;
    int bufferlen;

    if (IS_STRING(args[1])) {
        ObjString* data = AS_STRING(args[1]);
        buffer = (const uint8_t*)data->chars;
        bufferlen = data->length;
    } else {
        buffer = AS_BUFFER(args[1])->bytes;
        bufferlen = AS_BUFFER(args[1])->size;
    }

    const char* f = format;
    bool bigend = false;

    if (*f == '>') {
        bigend  = true;
        f++;
    } else if (*f == '<' || *f == '!') {
        bigend = false;
        f++;
    } else if (argCount >= 3) {
        if (!IS_BOOL(args[2])) {
            TYPE_ERROR("Struct.unpack() big-endian argument must be a boolean.");
            return NIL_VAL;
        }
        bigend = AS_BOOL(args[2]);
    }

    ObjArray* result = newArray();
    push(OBJ_VAL(result));

    int offset = 0;

    while (*f != '\0') {
        if (isspace((unsigned char)*f)) {
            f++;
            continue;
        }

        int64_t width64 = 0;
        bool hasWidth = false;
        while (isdigit((unsigned char)*f)) {
            width64 = width64 * 10 + (*f - '0');
            if (width64 > INT_MAX) {
                pop();
                runtimeError("Struct.unpack(): field width too large.");
                return NIL_VAL;
            }
            hasWidth = true;
            f++;
        }
        int width = (int)width64;

        const char type = *f;
        if (type == '\0') break;
        f++;

        int count = (hasWidth && type != 's' && type != 'x') ? width : 1;
        int elemSize = 0;

        switch (type) {
            case 'x':
            case 'b':
            case 'B': elemSize = 1; break;
            case 'h':
            case 'H': elemSize = 2; break;
            case 'i':
            case 'I': elemSize = 4; break;
            case 'q':
            case 'Q': elemSize = 8; break;
            case 'f': elemSize = 4; break;
            case 'd': elemSize = 8; break;
            case 's': elemSize = hasWidth ? width : (bufferlen - offset); break;
            default:
                      pop();
                      runtimeError("Unknown format specifier '%c'.", type);
                      return NIL_VAL;
        }

        int64_t requiredTotal64 = (type == 's' || type == 'x')
                ? (hasWidth ? (int64_t)width : (int64_t)elemSize)
                : ((int64_t)elemSize * count);

        if (requiredTotal64 < 0 || requiredTotal64 > (int64_t)bufferlen - offset) {
            pop();
            runtimeError("Buffer underflow: Data string is too short to unpack the specified format.");
            return NIL_VAL;
        }

        int requiredTotal = (int)requiredTotal64;

        if (type == 'x') {
            offset += requiredTotal;
        } else if (type == 's') {
            ObjString* str = copyString((const char*)buffer + offset, requiredTotal);
            push(OBJ_VAL(str));
            arrayAppend(result, OBJ_VAL(str));
            pop();
            offset += requiredTotal;
        } else {
            for (int c = 0; c < count; c++) {
                Value valObj;

                switch (type) {
                    case 'b':
                        {
                            int8_t val = (int8_t)buffer[offset];
                            valObj = INT_VAL(val);
                            offset += 1;
                            break;
                        }
                    case 'B':
                        {
                            uint8_t val = buffer[offset];
                            valObj = INT_VAL(val);
                            offset += 1;
                            break;
                        }
                    case 'h':
                    case 'H':
                        {
                            uint16_t u16;
                            if (bigend) {
                                u16 = (uint16_t)((buffer[offset] << 8) | buffer[offset + 1]);
                            } else {
                                u16 = (uint16_t)(buffer[offset] | (buffer[offset + 1] << 8));
                            }
                            if (type == 'h') {
                                valObj = INT_VAL((int16_t)u16);
                            } else {
                                valObj = INT_VAL(u16);
                            }
                            offset += 2;
                            break;
                        }
                    case 'i':
                    case 'I':
                        {
                            uint32_t u32;
                            if (bigend) {
                                u32 = ((uint32_t)buffer[offset] << 24) |
                                    ((uint32_t)buffer[offset + 1] << 16) |
                                    ((uint32_t)buffer[offset + 2] << 8) |
                                    (uint32_t)buffer[offset + 3];
                            } else {
                                u32 = (uint32_t)buffer[offset] |
                                    ((uint32_t)buffer[offset + 1] << 8) |
                                    ((uint32_t)buffer[offset + 2] << 16) |
                                    ((uint32_t)buffer[offset + 3] << 24);
                            }
                            if (type == 'i') {
                                valObj = INT_VAL((int32_t)u32);
                            } else {
                                valObj = INT_VAL(u32);
                            }
                            offset += 4;
                            break;
                        }
                    case 'q':
                    case 'Q':
                        {
                            uint64_t u64 = 0;
                            if (bigend) {
                                for (int i = 0; i < 8; i++) {
                                    u64 = (u64 << 8) | (uint64_t)buffer[offset + i];
                                }
                            } else {
                                for (int i = 7; i >= 0; i--) {
                                    u64 |= ((uint64_t)buffer[offset + i]) << (i * 8);
                                }
                            }
                            valObj = INT_VAL((int64_t)u64);
                            offset += 8;
                            break;
                        }
                    case 'f':
                        {
                            uint32_t bits = 0;
                            if (bigend) {
                                bits = ((uint32_t)buffer[offset] << 24) |
                                    ((uint32_t)buffer[offset + 1] << 16) |
                                    ((uint32_t)buffer[offset + 2] << 8) |
                                    (uint32_t)buffer[offset + 3];
                            } else {
                                bits = (uint32_t)buffer[offset] |
                                    ((uint32_t)buffer[offset + 1] << 8) |
                                    ((uint32_t)buffer[offset + 2] << 16) |
                                    ((uint32_t)buffer[offset + 3] << 24);
                            }
                            float value;
                            memcpy(&value, &bits, sizeof(value));
                            valObj = FLOAT_VAL((double)value);
                            offset += 4;
                            break;
                        }
                    case 'd':
                        {
                            uint64_t bits = 0;
                            if (bigend) {
                                for (int i = 0; i < 8; i++) {
                                    bits = (bits << 8) | (uint64_t)buffer[offset + i];
                                }
                            } else {
                                for (int i = 7; i >= 0; i--) {
                                    bits |= ((uint64_t)buffer[offset + i]) << (i * 8);
                                }
                            }
                            double value;
                            memcpy(&value, &bits, sizeof(value));
                            valObj = FLOAT_VAL(value);
                            offset += 8;
                            break;
                        }
                }
                arrayAppend(result, valObj);
            }
        }

    }
    pop();
    return OBJ_VAL(result);
}

//@ Struct
// Provides two methods, pack and unpack, for creating and splitting data.
void initStructClass() {
    ObjClass* structClass = defineBuiltinClass("Struct", vm.objectClass, NULL, true);
    ObjClass* structMeta = structClass->obj.klass;

    defineNativeMethod(structMeta, "pack", structPackNative);
    defineNativeMethod(structMeta, "unpack", structUnpackNative);
}

//@ GC
//: heap_growth_factor
// Set the heap growth factor. Default is 2.0. Must be 1.1 or greater.
// Requires:
//   Number: val
Value hgfGCNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("heap_growth_Factor() expects a numeric multiplier.");
        return NIL_VAL;
    }

    double val;

    if (IS_INT(args[0])) {
        val = (double)AS_INT(args[0]);
    } else if (IS_FLOAT(args[0])) {
        val = AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("heap_growth_Factor() expects a numeric multiplier.");
        return NIL_VAL;
    }

    if (val < 1.1) {
        runtimeError("Heap growth factor must be 1.1 or greater to avoid collection thrashing.");
        return NIL_VAL;
    }

    vm.heap_growth_factor = val;
    return args[0];
}

//@ GC
//: get_growth_factor
// Get the current growth factor
// Returns:
//   Float
Value get_hgfGCNative(int argCount, Value* args) {
    if (argCount > 1) {
        ARG_ERROR("get_growth_factor() takes 0 arguments.");
        return NIL_VAL;
    }

    return FLOAT_VAL(vm.heap_growth_factor);
}

//@ GC
//: set_log
// Toggle whether to log gc events.
// Requires:
//   Bool: enable
// Returns:
//   Bool: previous
Value gcSetlogNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_BOOL(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "set_log() takes a boolean.");
        return BOOL_VAL(vm.log_gc);
    }

    bool val = AS_BOOL(args[0]);
    bool prev = vm.log_gc;

    vm.log_gc = val;
    return BOOL_VAL(prev);
}

//@ GC
//: get_log
// Get current gc log value.
// Returns:
//   Bool
Value gcGetlogNative(int argCount, Value* args) {
    return BOOL_VAL(vm.log_gc);
}

//@ GC
//: bump_size
// Set bump size
// Requires:
//   Integer: bumpsize
// Returns:
//   Integer: bumpsize
Value bumpsizeGCNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("bump_size() expects a numeric byte size.");
        return NIL_VAL;
    }

    int64_t bumpBytes;

    if (IS_INT(args[0])) {
        bumpBytes = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        bumpBytes = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("bump_size() expects a numeric byte size.");
        return NIL_VAL;
    }

    if (bumpBytes < 0) {
        runtimeError("GC bump size cannot be negative.");
        return NIL_VAL;
    }

    if (bumpBytes < 4096) {
        runtimeError("GC bump size must be at least 4096 bytes (4Kb) to prevent thrashing.");
        return NIL_VAL;
    }

    vm.bump_size = (size_t)bumpBytes;

    return args[0];
}

//@ GC
//: get_bumpsize
// Get the current bumpsize
// Returns:
//   Integer
Value get_bumpsizeGCNative(int argCount, Value* args) {
    if (argCount > 1) {
        ARG_ERROR("get_bumpsize() takes 0 arguments.");
        return NIL_VAL;
    }

    return INT_VAL((int64_t)vm.bump_size);
}

//@ GC
//: stress_mode
// Set stress mode. Valid values are GC.NormalMode, GC.StressMode, GC.DisableMode
// Requires:
//   Integer: mode
// Returns:
//   Integer
Value stressmodeGCNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("stress_mode() expects an integer mode (GC.NormalMode, GC.StressMode, GC.DisabledMode.");
        return NIL_VAL;
    }

    int64_t mode;

    if (IS_INT(args[0])) {
        mode = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        mode = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("stress_mode() expects an integer mode (GC.NormalMode, GC.StressMode, GC.DisabledMode.");
        return NIL_VAL;
    }

    if (mode < 0 || mode > 2) {
        runtimeError("Invalid stress mode.");
        return NIL_VAL;
    }

    vm.stress_mode = (int)mode;

    return args[0];
}

//@ GC
//: get_stressmode
// Gets current stress mode
// Returns:
//   Integer
Value get_stressmodeGCNative(int argCount, Value* args) {
    if (argCount > 1) {
        ARG_ERROR("get_stressmode() takes 0 arguments.");
        return NIL_VAL;
    }

    return INT_VAL(vm.stress_mode);
}

//@ GC
//: type
// Set the gc type. GC.TypeLinear = Linear/Bump, GC.TypeMult = Multiplier
// Requires:
//   Integer: type
// Returns:
//   Integer: type
Value typeGCNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("type() expects an integer (GC.TypeLinear = Linear/Bump, GC.TypeMult = Multipler.");
        return NIL_VAL;
    }

    int64_t mode;

    if (IS_INT(args[0])) {
        mode = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        mode = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("type() expects an integer (GC.TypeLinear = Linear/Bump, GC.TypeMult Multipler.");
        return NIL_VAL;
    }

    if (mode < 0 || mode > 1) {
        runtimeError("Invalid GC strategy type. Use GC.TypeLinear (0) or GC.TypeMult (1).");
        return NIL_VAL;
    }

    vm.gctype = (int)mode;
    return args[0];
}

//@ GC
//: get_gctype
// Get the current gc type
// Returns:
//   Integer
Value get_typeGCNative(int argCount, Value* args) {
    if (argCount > 0) {
        ARG_ERROR("get_gctype() expects 0 arguments.");
        return NIL_VAL;
    }
    return INT_VAL(vm.gctype);
}

//@ GC
//: gc
// Run the GC. Also available under System.gc()
Value systemGCNative(int argCount, Value* args) {
    collectGarbage();
    return NIL_VAL;
}

//@ GC
//: stats
// Get gc stats
// Returns:
//   Map
Value gcStatsNative(int argCount, Value* args) {
    GC_SCOPE;

    ObjMap* stats = newMap();
    pushTemp(OBJ_VAL(stats));

    ObjString* keyStr = copyString("bytesAllocated", 14);
    pushTemp(OBJ_VAL(keyStr));
    mapSet(stats, OBJ_VAL(keyStr), INT_VAL((int64_t)vm.bytesAllocated));

    keyStr = copyString("nextGC", 6);
    pushTemp(OBJ_VAL(keyStr));
    mapSet(stats, OBJ_VAL(keyStr), INT_VAL((int64_t)vm.nextGC));

    keyStr = copyString("collections", 11);
    pushTemp(OBJ_VAL(keyStr));
    mapSet(stats, OBJ_VAL(keyStr), INT_VAL((int64_t)vm.gcCount));

    keyStr = copyString("tempStackDepth", 14);
    pushTemp(OBJ_VAL(keyStr));
    mapSet(stats, OBJ_VAL(keyStr), INT_VAL((int64_t)vm.tempCount));

    keyStr = copyString("globalRootsCount", 16);
    pushTemp(OBJ_VAL(keyStr));
    mapSet(stats, OBJ_VAL(keyStr), INT_VAL((int64_t)vm.globalRoots.count));

    return OBJ_VAL(stats);
}

//@ GC
// GC interface. Control various aspeccts of the garbage collector.
void initGCLibrary() {
    ObjClass* gcClass = defineBuiltinClass("GC", vm.objectClass, NULL, true);
    ObjClass* gcMeta = gcClass->obj.klass;

    defineNativeMethod(gcMeta, "heap_growth_factor", hgfGCNative);
    defineNativeMethod(gcMeta, "get_growth_factor", get_hgfGCNative);
    defineNativeMethod(gcMeta, "bump_size", bumpsizeGCNative);
    defineNativeMethod(gcMeta, "get_bumpsize", get_bumpsizeGCNative);
    defineNativeMethod(gcMeta, "stress_mode", stressmodeGCNative);
    defineNativeMethod(gcMeta, "get_stress_mode", get_stressmodeGCNative);
    defineNativeMethod(gcMeta, "type", typeGCNative);
    defineNativeMethod(gcMeta, "get_gctype", get_typeGCNative);
    defineNativeMethod(gcMeta, "set_log", gcSetlogNative);
    // same as System.gc()
    defineNativeMethod(gcMeta, "gc", systemGCNative);
    defineNativeMethod(gcMeta, "stats", gcStatsNative);


    defineClassConstant(gcClass, "NormalMode", INT_VAL(0));
    defineClassConstant(gcClass, "StressMode", INT_VAL(1));
    defineClassConstant(gcClass, "DisabledMode", INT_VAL(2));

    defineClassConstant(gcClass, "TypeLinear", INT_VAL(0));
    defineClassConstant(gcClass, "TypeMult", INT_VAL(1));
}

void ioDestructor(ObjInstance* inst) {
    if (inst->foreignPtr != NULL) {
        SocketInternal* so = (SocketInternal*)inst->foreignPtr;
        if (so->fd >= 0) {
            close(so->fd);
        }
        FREE(SocketInternal, inst->foreignPtr);
        inst->foreignPtr = NULL;
    }
}

//@ IO
// Base class for TCP and UDP.
// Should not be called directly.  Should use IO.tcp() or IO.udp() to get the specific type.
Value ioCallHandler(int argCount, Value* args) {
    ObjClass* klass = AS_CLASS(args[-1]);

    if (strcmp(klass->name->chars, "IO") == 0) {
        runtimeError("Cannot instantiate IO base class directly. Use IO.tcp() or IO.udp().");
        return NIL_VAL;
    }

    ObjInstance* instance = newInstance(klass);
    push(OBJ_VAL(instance));

    int sockType = (strcmp(klass->name->chars, "udp") == 0) ? SOCK_DGRAM : SOCK_STREAM;

    int fd = socket(AF_INET, sockType, 0);
    if (fd == -1) {
        pop();
        runtimeError("Could not create OS socket.");
        return NIL_VAL;
    }

    if (sockType == SOCK_STREAM) {
        int opt = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
    }

    SocketInternal* so = ALLOCATE(SocketInternal, 1);
    so->fd = fd;
    so->type = sockType;
    so->connected = false;

    instance->foreignPtr = so;
    pop();

    return OBJ_VAL(instance);
}

/*
Value ioTcpNative(int argCount, Value* args) {
    Value tcpClassVal;
    if (!tableGet(&vm.globals, copyString("Tcp", 3), &tcpClassVal)) {
    }
}
*/

//@ IO
//: inspect
// Low level function to print io internal information. Prints directly to stdout.
Value ioInspectNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);
    if (instance->foreignPtr != NULL) {
        SocketInternal* so = (SocketInternal*)instance->foreignPtr;
        printf("========\n");
        printf("fd: %d\n", so->fd);
        printf("type: %d\n", so->type);
        printf("connected: %s\n", so->connected == true ? "TRUE" : "FALSE");
        printf("========\n");
    } else {
        printf("[Socket]: <Closed/Deallocated>\n");
    }

    return NIL_VAL;
}

//@ IO
//: connect
// Connect to a remote endpoint. All data is internal to the class.
// Requires:
//   String: ip
//   Integer: port
// Returns:
//   Bool
Value ioConnectNative(int argCount, Value* args) {
    clearLastError();

    if (argCount < 2) {
        ARG_ERROR("Connect expects at least 2 arguments: (ip, port).");
        return errorResult("Connect expects at least 2 arguments: (ip, port).");
    }

    if (!IS_STRING(args[0])) {
        TYPE_ERROR("Connect expects a string for the host argument.");
        return errorResult("Invalid host argument type.");
    }

    int64_t portVal;
    if (IS_INT(args[1])) {
        portVal = AS_INT(args[1]);
    } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
        portVal = (int64_t)AS_FLOAT(args[1]);
    } else {
        TYPE_ERROR("Connect expects an integer port.");
        return errorResult("Invalid port type.");
    }

    if (portVal < 0 || portVal > 65535) {
        TYPE_ERROR("Port must be an integer between 0 and 65535.");
        return errorResult("Invalid port value.");
    }
    int port = (int)portVal;

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL) {
        return errorResult("Socket not initialized.");
    }

    if (so->connected) {
        return errorResult("Socket is already connected.");
    }

    double timeoutVal = 0.0;
    if (argCount > 2) {
        if (IS_INT(args[2])) {
            timeoutVal = (double)AS_INT(args[2]);
        } else if (IS_FLOAT(args[2])) {
            timeoutVal = AS_FLOAT(args[2]);
        } else {
            TYPE_ERROR("Timeout must be a numeric value.");
            return errorResult("Invalid timeout type.");
        }

        if (timeoutVal < 0.0) {
            runtimeError("Timeout cannot be negative.");
            return errorResult("Negative timeout.");
        }
    }

    if (so->fd == -1) {
        so->fd = socket(AF_INET, so->type, 0);
        if (so->fd == -1) {
            return errorResult("Failed to re-open socket.");
        }
    }

    const char* host = AS_CSTRING(args[0]);
    char portStr[6];
    snprintf(portStr, sizeof(portStr), "%d", port);

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = so->type;

    int status = getaddrinfo(host, portStr, &hints, &res);
    if (status != 0) {
        return errorResult("getaddrinfo: %s", gai_strerror(status));
    }

    int flags = fcntl(so->fd, F_GETFL, 0);
    if (timeoutVal > 0.0) {
        fcntl(so->fd, F_SETFL, flags | O_NONBLOCK);
    }

    int cres = connect(so->fd, res->ai_addr, res->ai_addrlen);

    if (cres < 0 && errno != EINPROGRESS) {
        freeaddrinfo(res);
        if (timeoutVal > 0.0) fcntl(so->fd, F_SETFL, flags);
        return errorResult("Immediate connection failure: %s", strerror(errno));
    }

    if (cres != 0) {
        struct pollfd pfd;
        pfd.fd = so->fd;
        pfd.events = POLLOUT;

        int timeout_ms = (int)(timeoutVal * 1000.0);
        int poll_res = pollWithEvents(&pfd, 1, timeout_ms);

        if (poll_res <= 0) {
            if (timeoutVal > 0.0) fcntl(so->fd, F_SETFL, flags);
            close(so->fd);
            so->fd = -1;
            freeaddrinfo(res);
            return errorResult("Connection timed out afte %g seconds", timeoutVal);
        }

        int so_error;
        socklen_t len = sizeof(so_error);
        getsockopt(so->fd, SOL_SOCKET, SO_ERROR, &so_error, &len);
        if (so_error != 0) {
            if (timeoutVal > 0.0) fcntl(so->fd, F_SETFL, flags);
            close(so->fd);
            so->fd = -1;
            freeaddrinfo(res);
            return errorResult("Connect error: %s", strerror(so_error));
        }
    }

    if (timeoutVal > 0.0) {
        fcntl(so->fd, F_SETFL, flags);
    }

    freeaddrinfo(res);
    so->connected = true;
    return okResult(BOOL_VAL(true));
}

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

//@ IO
//: send
// Send data through a connection. Should be connected firsst.
// Requires:
//   String: data
// Returns:
//   Result: bytessent
Value ioSendNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "send() expects a string as the first argument.");
        return errorResult("%s", "send() expects a string as the first argument.");
    }

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL || so->fd == -1 || !so->connected) {
        return errorResult("%s", "Socket is not initialized or connected.");
    }

    ObjString* data = AS_STRING(args[0]);

    ssize_t bytesSent = send(so->fd, data->chars, data->length, MSG_NOSIGNAL);

    if (bytesSent < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return okResult(INT_VAL(0));
        }
        return errorResult("Socket write error: %s.", strerror(errno));
    }
    
    return okResult(FLOAT_VAL((double)bytesSent));
}

//@ IO
//: recv
// Receive data from remote. Requires size of buffer for max amount of data to receive.
// Result is data, length is amount of data received, which could be less than max size.
// Requires:
//   Integer: buffersize
// Returns:
//   Result: data
Value ioRecvNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("recv() expects a buffer size number as the first argument.");
        return errorResult("recv() expects a buffer size number as the first argument.");
    }

    int64_t requestedLength;
    if (IS_INT(args[0])) {
        requestedLength = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        requestedLength = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("recv() expects a buffer size number as the first argument.");
        return errorResult("recv() expects a buffer size number as the first argument.");
    }

    if (requestedLength <= 0) {
        runtimeError("recv() buffer size must be greater than 0.");
        return errorResult("recv() buffer size must be greater than 0.");
    }

    if (requestedLength > 16 * 1024 * 1024) {
        runtimeError("recv() buffer size exceeds maximum limit of 16MB.");
        return errorResult("recv() buffer size exceeds maximum limit of 16MB.");
    }

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL || so->fd == -1 || !so->connected) {
        runtimeError("Socket is not initialized or connected.");
        return errorResult("Socket is not initialized or connected.");
    }

    int length = (int)requestedLength;
    char* buffer = (char*)malloc(length);

    if (buffer == NULL) {
        return errorResult("Out of memory allocating receiver buffer.");
    }

    // Preserve blocking/blocking-with-timeout semantics, but service timers
    // and signals while we wait for the socket to become readable.
    int flags = fcntl(so->fd, F_GETFL, 0);
    if (flags >= 0 && !(flags & O_NONBLOCK)) {
        int timeoutMs = -1;
        struct timeval rcvTimeout;
        socklen_t optLen = sizeof(rcvTimeout);
        if (getsockopt(so->fd, SOL_SOCKET, SO_RCVTIMEO,
                    &rcvTimeout, &optLen) == 0 &&
                (rcvTimeout.tv_sec > 0 || rcvTimeout.tv_usec > 0)) {
            timeoutMs = (int)(rcvTimeout.tv_sec * 1000
                    + rcvTimeout.tv_usec / 1000);
            if (timeoutMs <= 0) timeoutMs = 1;
        }

        struct pollfd pfd = { .fd = so->fd, .events = POLLIN };
        int ready = pollWithEvents(&pfd, 1, timeoutMs);
        if (ready < 0) {
            int errsv = errno;
            free(buffer);
            return errorResult("Socket read error: %s", strerror(errsv));
        }
        if (ready == 0 || so->fd == -1) {
            free(buffer);
            ObjString* emptyStr = copyString("", 0);
            push(OBJ_VAL(emptyStr));
            Value resultVal = okResult(OBJ_VAL(emptyStr));
            pop();
            return resultVal;
        }
    }

    ssize_t bytesRead = recv(so->fd, buffer, length, 0);

    if (bytesRead < 0 ) {
        free(buffer);

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            ObjString* emptyStr = copyString("", 0);
            push(OBJ_VAL(emptyStr));
            Value resultVal = okResult(OBJ_VAL(emptyStr));
            pop();
            return resultVal;
        }
        return errorResult("Socket read error: %s", strerror(errno));
    }

    if (bytesRead == 0) {
        free(buffer);
        return errorResult("Connection closed by peer.");
    }

    ObjString* result = copyString(buffer, (int)bytesRead);
    free(buffer);

    push(OBJ_VAL(result));
    Value resultVal = okResult(OBJ_VAL(result));
    pop();

    return resultVal;
}

//@ IO
//: listen
// Listen on a port
// Requires:
//   Integer: port
// Returns:
//   Result
Value ioListenNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("listen() expects a port number as the first argument.");
        return errorResult("listen() expects a port number as the first argument.");
    }

    int64_t portVal;
    if (IS_INT(args[0])) {
        portVal = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        portVal = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("listen() expects a port number as the first argument.");
        return errorResult("listen() expects a port number as the first argument.");
    }

    if (portVal < 0 || portVal > 65535) {
        runtimeError("Port number must be between 0 and 65535.");
        return errorResult("Port number must be between 0 and 65535.");
    }
    int port = (int)portVal;

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL || so->fd == -1) {
        runtimeError("Socket is not initialized.");
        return errorResult("Socket is not initialized.");
    }


    int opt = 1;
    if (setsockopt(so->fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        fprintf(stderr, "[Warning] Faile dto set SO_REUSEADDR: %s\n", strerror(errno));
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(so->fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        return errorResult("Could not bind to port %d: %s", port, strerror(errno));
    }

    if (listen(so->fd, 128) < 0) {
        return errorResult("Could not listen on socket: %s", strerror(errno));
    }

    return okResult(args[-1]);
}

//@ IO
//: accept
// Accept a connection
// Returns:
//   TCP: instance
Value ioAcceptNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL || so->fd == -1) {
        runtimeError("Server socket is not initialized.");
        return errorResult("Server socket is not initialized.");
    }

    // Blocking accepts service timers/signals in short slices. Non-blocking
    // sockets keep their immediate-return behavior.
    int flags = fcntl(so->fd, F_GETFL, 0);
    if (flags >= 0 && !(flags & O_NONBLOCK)) {
        struct pollfd pfd = { .fd = so->fd, .events = POLLIN };
        int ready = pollWithEvents(&pfd, 1, -1);
        if (ready < 0) {
            return errorResult("Accept failed: %s", strerror(errno));
        }
        if (so->fd == -1) {
            return okResult(NIL_VAL);
        }
    }

    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);

    int client_fd = accept(so->fd, (struct sockaddr*)&client_addr, &client_len);

    if (client_fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return okResult(NIL_VAL);
        }

        return errorResult("Accept failed: %s", strerror(errno));
    }
    
    ObjClass* tcpClass = instance->obj.klass;
    ObjInstance* client_instance = newInstance(tcpClass);

    push(OBJ_VAL(client_instance));

    SocketInternal* client_so = ALLOCATE(SocketInternal, 1);
    client_so->fd = client_fd;
    client_so->type = SOCK_STREAM;
    client_so->connected = true;
    client_instance->foreignPtr = client_so;

    Value resultVal = okResult(OBJ_VAL(client_instance));

    pop();

    return resultVal;
}

//@ IO
//: bind
// Bind to an ip and port
// Requires:
//   String: ip
//   Integer: port
// Returns:
//   Result
Value ioBindNative(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("bind() expects an IP address string and a port number.");
        return errorResult("bind() expects an IP address string and a port number.");
    }

    if (!IS_STRING(args[0])) {
        TYPE_ERROR("bind() expects an IP address string as the first argument.");
        return errorResult("bind() expects an IP address string as the first argument.");
    }

    int64_t portVal;
    if (IS_INT(args[1])) {
        portVal = AS_INT(args[1]);
    } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
        portVal = (int64_t)AS_FLOAT(args[1]);
    } else {
        TYPE_ERROR("bind() expects a port integer.");
        return errorResult("bind() expects a port integer.");
    }

    if (portVal < 0 || portVal > 65535) {
        runtimeError("Port number must be between 0 and 65535.");
        return errorResult("Port number must be between 0 and 65535.");
    }
    int port = (int)portVal;

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL || so->fd == -1) {
        runtimeError("Socket is not initialized.");
        return errorResult("Socket is not initialized.");
    }

    ObjString* ipStr = AS_STRING(args[0]);
    const char* ip = ipStr->chars;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0) {
        return errorResult("Invalid IP address format: %s", ip);
    }

    int opt = 1;
    if (setsockopt(so->fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        fprintf(stderr, "[Warning] Failed to get SO_REUSEADDR: %s\n", strerror(errno));
    }

    if (bind(so->fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        return errorResult("Could not bind to %s:%d: %s", ip, port, strerror(errno));
    }

    return okResult(args[-1]);
}

//@ IO
//: readable
// Checks if there is data to be read.
// Returns:
//   Result: readable
Value ioReadableNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL || so->fd == -1) {
        return errorResult("Socket is not initialized.");
    }

    struct pollfd pfd;
    pfd.fd = so->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int ready = poll(&pfd, 1, 0);

    if (ready < 0) {
        return errorResult("Failed to check socket readability: %s", strerror(errno));
    }

    bool isReadable = (ready > 0) && (pfd.revents & (POLLIN | POLLHUP | POLLERR));

    return okResult(BOOL_VAL(isReadable));
}

//@ IO
//: close
// Close an io connection. Resets it completely, it cannot be reused. Should be discarded
// and a new instance created.
// Returns:
//   Result
Value ioCloseNative(int argCount, Value* args) {
    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL) {
        return okResult(NIL_VAL);
    }

    if (so->fd != -1) {
        if (so->type == SOCK_STREAM && so->connected) {
            shutdown(so->fd, SHUT_RDWR);
        }
        close(so->fd);
        so->fd = -1;
        so->connected = false;
    }

    return okResult(NIL_VAL);
}

//@ IO
//: poll
// Checks socket instances to see which ones have active events.
// Requires:
//   Array: instances
// Returns:
//   Array
Value ioPollNative(int argCount, Value* args) {
    if (!IS_CLASS(args[-1])) {
        return errorResult("poll() must be called on the IO.class.");
    }

    if (argCount < 1 || !IS_ARRAY(args[0])) {
        return errorResult("poll() must have an array of sockets as the first argument.");
    }

    int timeout = -1;
    if (argCount > 1) {
        if (IS_INT(args[1])) {
            timeout = (int)AS_INT(args[1]);
        } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
            timeout = (int)AS_FLOAT(args[1]);
        } else {
            return errorResult("Timeout must be an integer millisecond value.");
        }
    }

    int eventMask = POLLIN;
    if (argCount > 2) {
        if (IS_INT(args[2])) {
            eventMask = (int)AS_INT(args[2]);
        } else if (IS_FLOAT(args[2]) && isExactInteger(AS_FLOAT(args[2]))) {
            eventMask = (int)AS_FLOAT(args[2]);
        } else {
            return errorResult("Event mask must be an integer value.");
        }
    }

    ObjArray* socket_array = AS_ARRAY(args[0]);

    int max_fds = socket_array->count > 0 ? socket_array->count : 1;
    struct pollfd* fds = malloc(max_fds * sizeof(struct pollfd));
    if (fds == NULL) {
        return errorResult("Out of memory.");
    }

    // Snapshot the polled sockets and keep them rooted while pollWithEvents()
    // runs. A timer or signal callback can run during the wait and mutate the
    // caller's array or close a socket; the snapshot keeps the fds index
    // aligned with the instances that produced them.
    ObjArray* polled = newArray();
    push(OBJ_VAL(polled));

    int valid_fd_count = 0;

    for (int i = 0; i < socket_array->count; i++) {
        Value item = socket_array->values[i];
        if (!IS_INSTANCE(item)) continue;

        ObjInstance* instance = AS_INSTANCE(item);
        SocketInternal* so = (SocketInternal*)instance->foreignPtr;

        if (so != NULL && so->fd != -1) {
            fds[valid_fd_count].fd = so->fd;
            fds[valid_fd_count].events = eventMask;
            fds[valid_fd_count].revents = 0;
            arrayAppend(polled, item);
            valid_fd_count++;
        }
    }

    int pollResult = pollWithEvents(fds, valid_fd_count, timeout);

    if (pollResult < 0) {
        int errsv = errno;
        pop();
        free(fds);
        return errorResult("Poll failed: %s", strerror(errsv));
    }

    ObjArray* array = newArray();
    push(OBJ_VAL(array));

    if (pollResult > 0) {
        for (int i = 0; i < valid_fd_count; i++) {
            short revents = fds[i].revents;
            if (revents == 0) continue;

            Value item = polled->values[i];
            ObjInstance* instance = AS_INSTANCE(item);
            SocketInternal* so = (SocketInternal*)instance->foreignPtr;

            // A callback may have closed this socket while we were blocked.
            if (so == NULL || so->fd == -1) continue;

            if (revents & (eventMask | POLLERR | POLLHUP)) {
                arrayAppend(array, item);
            }
        }
    }

    free(fds);

    Value resultVal = okResult(OBJ_VAL(array));
    pop();
    pop();
    return resultVal;
}

//@ IO
//: set_recv_timeout
// Set receive timeout
Value ioSetRecvTimeoutNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("set_recv_timeout() expects a timeout in milliseconds.");
        return errorResult("set_recv_timeout() expects a timeout in milliseconds.");
    }

    int64_t requestedMs;
    if (IS_INT(args[0])) {
        requestedMs = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        requestedMs = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("set_recv_timeout() expects a timeout in milliseconds.");
        return errorResult("set_recv_timeout() expects a timeout in milliseconds.");
    }

    if (requestedMs < 0) {
        runtimeError("Timeout value cannot be negative.");
        return errorResult("Timeout value cannot be negative.");
    }

    ObjInstance* instance = AS_INSTANCE(args[-1]);
    SocketInternal* so = (SocketInternal*)instance->foreignPtr;

    if (so == NULL || so->fd == -1) {
        return errorResult("Socket is not initialized.");
    }

    int ms = (int)requestedMs;

    struct timeval timeout;
    timeout.tv_sec = ms / 1000;
    timeout.tv_usec = (ms % 1000) * 1000;

    if (setsockopt(so->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
        return errorResult("Failed to set receive timeout: %s", strerror(errno));
    }

    return okResult(args[-1]);
}

void initIOClass() {
    ObjClass* ioClass = defineBuiltinClass("IO", vm.objectClass, NULL, true);

    ioClass->callHandler = ioCallHandler;
    ioClass->destructor = ioDestructor;

    ObjClass* tcpClass = defineBuiltinClass("tcp", ioClass, NULL, false);

    tcpClass->callHandler = ioCallHandler;
    tcpClass->destructor = ioDestructor;

    push(OBJ_VAL(tcpClass));
    ObjString* tcpName = copyString("tcp", 3);
    push(OBJ_VAL(tcpName));
    tableSet(&ioClass->fields, tcpName, OBJ_VAL(tcpClass));

    pop();
    pop();

    ObjClass* udpClass = defineBuiltinClass("udp", ioClass, NULL, false);

    udpClass->callHandler = ioCallHandler;
    udpClass->destructor = ioDestructor;

    push(OBJ_VAL(udpClass));
    ObjString* udpName = copyString("udp", 3);
    push(OBJ_VAL(udpName));
    tableSet(&ioClass->fields, udpName, OBJ_VAL(udpClass));

    pop();
    pop();

    defineNativeMethod(ioClass, "inspect", ioInspectNative);
    defineNativeMethod(ioClass, "connect", ioConnectNative);
    defineNativeMethod(ioClass, "send", ioSendNative);
    defineNativeMethod(ioClass, "recv", ioRecvNative);
    defineNativeMethod(ioClass, "listen", ioListenNative);
    defineNativeMethod(ioClass, "accept", ioAcceptNative);
    defineNativeMethod(ioClass, "bind", ioBindNative);
    defineNativeMethod(ioClass, "readable", ioReadableNative);
    defineNativeMethod(ioClass, "close", ioCloseNative);
    defineNativeMethod(ioClass, "poll", ioPollNative);
    defineNativeMethod(ioClass, "set_recv_timeout", ioSetRecvTimeoutNative);

    defineClassConstant(ioClass, "PollIn", INT_VAL(POLLIN));
    defineClassConstant(ioClass, "PollOut", INT_VAL(POLLOUT));
    defineClassConstant(ioClass, "PollErr", INT_VAL(POLLERR));
    defineClassConstant(ioClass, "PollHup", INT_VAL(POLLHUP));
}

//@ System
//: time
// Get the current value of time()
// Returns:
//   Integer
Value systemTimeNative(int argCount, Value* args) {
    if (argCount > 0) {
        ARG_ERROR("time() takes 0 arguments.");
        return NIL_VAL;
    }

    return INT_VAL((int64_t)time(NULL));
}

//@ System
//: realtime
// Gets the realtime.
Value systemRealtimeNative(int argCount, Value* args) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    double epoch_ms = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
    return FLOAT_VAL(epoch_ms);
}

//@ System
//: sysstats
// Gets system stats, mostly from rusage
// Returns:
//   Map
Value systemSysStatsNative(int argCount, Value* args) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double real_sec = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;

    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);

    double user_sec = (double)usage.ru_utime.tv_sec + ((double)usage.ru_utime.tv_usec / 1e6);
    double sys_sec = (double)usage.ru_stime.tv_sec + ((double)usage.ru_stime.tv_usec / 1e6);

    struct rusage child_usage;
    getrusage(RUSAGE_CHILDREN, &child_usage);

    double child_user_sec = (double)child_usage.ru_utime.tv_sec +
        ((double)child_usage.ru_utime.tv_usec / 1e6);
    double child_sys_sec = (double)child_usage.ru_stime.tv_sec +
        ((double)child_usage.ru_stime.tv_usec / 1e6);

    ObjMap* map = newMap();
    push(OBJ_VAL(map));
    
    safeMapSetString(map, "real", 4, FLOAT_VAL(real_sec));
    safeMapSetString(map, "user", 4, FLOAT_VAL(user_sec));
    safeMapSetString(map, "sys", 3, FLOAT_VAL(sys_sec));
    safeMapSetString(map, "child_user", 10, FLOAT_VAL(child_user_sec));
    safeMapSetString(map, "child_sys", 9, FLOAT_VAL(child_sys_sec));
    safeMapSetString(map, "maxrss", 6, FLOAT_VAL(usage.ru_maxrss));
    safeMapSetString(map, "minflt", 6, FLOAT_VAL(usage.ru_minflt));
    safeMapSetString(map, "majflt", 6, FLOAT_VAL(usage.ru_majflt));
    safeMapSetString(map, "inblock", 7, FLOAT_VAL(usage.ru_inblock));
    safeMapSetString(map, "oublock", 7, FLOAT_VAL(usage.ru_oublock));
    safeMapSetString(map, "nvcsw", 5, FLOAT_VAL(usage.ru_nvcsw));
    safeMapSetString(map, "nivcsw", 6, FLOAT_VAL(usage.ru_nivcsw));

    pop();
    return OBJ_VAL(map);
}

//@ System
//: exit
// Exit from program
// Returns:
//   Integer
Value systemExitNative(int argCount, Value* args) {
    int code = 0;
    if (argCount > 0) {
        int64_t rawCode;

        if (IS_INT(args[0])) {
            rawCode = AS_INT(args[0]);
        } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
            rawCode = (int64_t)AS_FLOAT(args[0]);
        } else {
            TYPE_ERROR("exit() expects an integer exit code.");
            return NIL_VAL;
        }


        if (rawCode < 0 || rawCode > 255) {
            fprintf(stderr, "exit() Warning: exit code %" PRId64 " is out of range (0-255).", rawCode);
            code = (int)(uint8_t)rawCode;
        } else {
            code = rawCode;
        }
    }

    // Run remaining defer and at_exit hooks before terminating. The hook
    // sequence itself is guarded against re-entry from an at_exit hook.
    runExitHooks();
    exit(code);

    return NIL_VAL;
}

static void setMapField(ObjMap* map, const char* name, double value) {
    ObjString* key = copyString(name, (int)strlen(name));
    push(OBJ_VAL(key));
    tableSet2(&map->items, OBJ_VAL(key), FLOAT_VAL(value));
    pop();
}

static void setMapIntField(ObjMap* map, const char* name, int64_t value) {
    ObjString* key = copyString(name, (int)strlen(name));
    push(OBJ_VAL(key));
    tableSet2(&map->items, OBJ_VAL(key), INT_VAL(value));
    pop();
}

typedef struct {
    unsigned long size, resident, share, text, lib, data, dt;
} statm_t;

//@ System
//: mem
// Get memory stats from statm
// Returns:
//   Map
Value systemMemNative(int argCount, Value* args) {
    ObjMap* memmap = newMap();
    push(OBJ_VAL(memmap));

    statm_t res;
    const char* statm_path = "/proc/self/statm";
    FILE *f = fopen(statm_path, "r");
    if (!f) {
        int errsv = errno;
        char* errmsg = strerror(errsv);
        setLastError(errsv, "%s", errmsg);
        runtimeError("Error reading statm: %s\n", errmsg);
        pop();
        return NIL_VAL;
    }

    if (7 != fscanf(f, "%lu %lu %lu %lu %lu %lu %lu",
                &res.size, &res.resident, &res.share, &res.text,
                &res.lib, &res.data, &res.dt)) {
        int errsv = errno;
        char* errmsg = strerror(errsv);
        setLastError(errsv, "%s", errmsg);
        runtimeError("Error parsing statm: %s\n", errmsg);
        fclose(f);
        pop();
        return NIL_VAL;
    }
    fclose(f);

    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) page_size = 4096;

    setMapField(memmap, "size", (int64_t)res.size * page_size);
    setMapField(memmap, "resident", (int64_t)res.resident * page_size);
    setMapField(memmap, "share", (int64_t)res.share * page_size);
    setMapField(memmap, "text", (int64_t)res.text * page_size);
    setMapField(memmap, "data", (int64_t)res.data * page_size);

    return pop();
}

//@ System
//: backtrace
// Get the current backtrace
// Returns:
//   Array
Value systemBacktraceNative(int argCount, Value* args) {
    (void)argCount;
    (void)args;

    ObjArray* stackTrace = newArray();
    push(OBJ_VAL(stackTrace));

    for (int i = vm.frameCount - 1; i >= 0; i--) {
        CallFrame* frame = &vm.frames[i];
        ObjFunction* function = frame->closure->function;
        size_t instruction = frame->ip - function->chunk.code - 1;
        int line = getLine(&function->chunk, instruction);

        const char* file = function->filename ? function->filename->chars : "unknown";
        const char* fnName = (function->name == NULL) ? "script" : function->name->chars;

        int len = snprintf(NULL, 0, "[%s:%d] in %s%s",
                file, line, fnName, (function->name == NULL) ? "" : "()");
        if (len < 0) continue;

        char* lineBuffer = ALLOCATE(char, (size_t)len + 1);
        snprintf(lineBuffer, (size_t)len + 1, "[%s:%d] in %s%s",
                file, line, fnName, (function->name == NULL) ? "" : "()");

        ObjString* lineStr = takeString(lineBuffer, len);
        push(OBJ_VAL(lineStr));
        arrayAppend(stackTrace, OBJ_VAL(lineStr));
        pop();
    }

    pop();
    return OBJ_VAL(stackTrace);
}

//@ System
//: reset_stack
// Clears from top of stack to end, for diagnostic purposes only.
Value systemResetStackNative(int argCount, Value* args) {
    for (Value* slot = vm.stackTop; slot < vm.stack + STACK_MAX; slot++) {
        *slot = NIL_VAL;
    }
    return NIL_VAL;
}

//@ System
//: show_stack
// Prints out the size of the stack
Value systemShowStackNative(int argCount, Value* args) {
    printf("[SHOW_STACK]: stack: %d\n", (int)(vm.stackTop - vm.stack));
    return NIL_VAL;
}

//@ System
//: get_precision
// Get the floating point precision
// Returns:
//   Integer: current precision
Value systemGetPrecisionNative(int argCount, Value* args) {
    return INT_VAL(vm.numPrecision);
}

//@ System
//: set_precision
// Set the floating point precision
// Requires:
//   Integer: precision
// Returns:
//   Integer: precision
Value systemSetPrecisionNative(int argCount, Value* args) {
    if (argCount > 0) {
        int64_t precisionVal;

        if (IS_INT(args[0])) {
            precisionVal = AS_INT(args[0]);
        } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
            precisionVal = (int64_t)AS_FLOAT(args[0]);
        } else {
            TYPE_ERROR("set_precision() expects a number argument.");
            return NIL_VAL;
        }

        if (precisionVal < 0) precisionVal = 0;
        if (precisionVal > 20) precisionVal = 20;

        vm.numPrecision = precisionVal;
    }

    return INT_VAL(vm.numPrecision);
}

//@ System
//: set_notation
// Set notation style: 0 = %g, 1 = %e, 2 = %f
// Requires:
//   Integer: type
// Returns:
//   Integer: type
Value systemSetNotationNative(int argCount, Value* args) {
    if (argCount > 0) {
        int64_t styleVal;

        if (IS_INT(args[0])) {
            styleVal = AS_INT(args[0]);
        } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
            styleVal = (int64_t)AS_FLOAT(args[0]);
        } else {
            TYPE_ERROR("set_notation() expects a number argument.");
            return NIL_VAL;
        }

        if (styleVal < 0 || styleVal > 2) {
            runtimeError("Invalid notation style type.");
            return NIL_VAL;
        }

        vm.numNotation = (int)styleVal;
    }

    return INT_VAL(vm.numNotation);
}

//@ System
//: debug_print
// Set debug print mode, print code generation
// Requires:
//   Bool: mode
// Returns;
//   Bool: mode
Value systemDebugPrintNative(int argCount, Value* args) {
    if (argCount > 0) {
        if (!IS_BOOL(args[0])) {
            TYPE_ERROR("debug_print() expects a boolean argument.");
            return NIL_VAL;
        }
        vm.debugPrintCode = AS_BOOL(args[0]);
    }
    return BOOL_VAL(vm.debugPrintCode);
}

//@ System
//: trace
// Set trace mode
// Requires:
//   Bool: mode
// Returns:
//   Bool: mode
Value systemTraceNative(int argCount, Value* args) {
    if (argCount > 0) {
        if (!IS_BOOL(args[0])) {
            TYPE_ERROR("trace() expects a boolean argument.");
        }
        vm.debugTraceExecution = AS_BOOL(args[0]);
    }
    return BOOL_VAL(vm.debugTraceExecution);
}

Value systemStrictNative(int argCount, Value* args) {
    if (argCount > 0) {
        if (!IS_BOOL(args[0])) {
            TYPE_ERROR("strict() expects a boolean argument.");
            return NIL_VAL;
        }
        vm.strictMode = AS_BOOL(args[0]);
    }
    return BOOL_VAL(vm.strictMode);
}

Value systemWarnNative(int argCount, Value* args) {
    if (argCount > 0) {
        if (!IS_BOOL(args[0])) {
            TYPE_ERROR("warn() expects a boolean argument.");
            return NIL_VAL;
        }
        vm.warnMode = AS_BOOL(args[0]);
    }
    return BOOL_VAL(vm.warnMode);
}

//@ System
//: sleep
// Pause for some time, can be Int or Float
// Requires:
//   Number: duration
// Returns
Value systemSleepNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("System.sleep() requires a numeric duration in seconds.");
        return NIL_VAL;
    }

    double totalSeconds;

    if (IS_INT(args[0])) {
        int64_t sec = AS_INT(args[0]);
        if (sec < 0) sec = 0;
        totalSeconds = (double)sec;
    } else if (IS_FLOAT(args[0])) {
        totalSeconds = AS_FLOAT(args[0]);
        if (totalSeconds < 0) totalSeconds = 0;
    } else {
        TYPE_ERROR("System.sleep() requires a numeric duration in seconds.");
        return NIL_VAL;
    }

    double totalMs = totalSeconds * 1000.0 + 0.5;
    if (totalMs > 9.0e18) totalMs = 9.0e18;
    sleepMsWithEvents((int64_t)totalMs);

    return NIL_VAL;
}

//@ System
//: get_includes
// Get include path list
// Returns:
//   Array: list of include paths
Value systemGetIncludesNative(int argCount, Value* args) {
    if (vm.includePaths == NULL) return NIL_VAL;

    ObjArray* copy = duplicateArray(vm.includePaths);
    return OBJ_VAL(copy);
}

//@ System
//: add_include
// Add aa path to include list
// Requires:
//   String: path
// Returns:
//   Bool: true if successful
Value systemAddIncludeNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        return BOOL_VAL(false);
    }

    arrayAppend(vm.includePaths, args[0]);
    return BOOL_VAL(true);
}

//@ System
//: remove_include
// Remove path from include list
// Requires:
//   String: path
// Returns:
//   Array: current include path list
Value systemRemoveIncludeNative(int argCount, Value* args) {
    if (argCount != 1 || !IS_STRING(args[0])) {
        return NIL_VAL;
    }

    ObjString* target = AS_STRING(args[0]);
    ObjArray* currentPaths = vm.includePaths;
    if (currentPaths == NULL) return NIL_VAL;

    ObjArray* filteredPaths = newArray();
    push(OBJ_VAL(filteredPaths));

    bool removed = false;
    for (int i = 0; i < currentPaths->count; i++) {
        Value val = currentPaths->values[i];
        if (IS_STRING(val)) {
            ObjString* str = AS_STRING(val);
            if (str == target || (str->length == target->length &&
                    memcmp(str->chars, target->chars, target->length) == 0)) {
                removed = true;
                continue;
            }
        }
        arrayAppend(filteredPaths, val);
    }

    pop();
    if (removed) {
        vm.includePaths = filteredPaths;
    }
    ObjArray* copy = duplicateArray(vm.includePaths);
    return OBJ_VAL(copy);
}

void defineSignalConstants(ObjClass* sg) {
#define DEFINE_SIG(name) \
    defineClassConstant(sg, #name, INT_VAL(SIG##name))

#ifdef SIGHUP
    DEFINE_SIG(HUP);
#endif
#ifdef SIGINT
    DEFINE_SIG(INT);
#endif
#ifdef SIGQUIT
    DEFINE_SIG(QUIT);
#endif
#ifdef SIGILL
    DEFINE_SIG(ILL);
#endif
#ifdef SIGTRAP
    DEFINE_SIG(TRAP);
#endif
#ifdef SIGABRT
    DEFINE_SIG(ABRT);
#endif
#ifdef SIGKILL
    DEFINE_SIG(KILL);
#endif
#ifdef SIGUSR1
    DEFINE_SIG(USR1);
#endif
#ifdef SIGUSR2
    DEFINE_SIG(USR2);
#endif
#ifdef SIGTERM
    DEFINE_SIG(TERM);
#endif
#ifdef SIGCHLD
    DEFINE_SIG(CHLD);
#endif
#ifdef SIGSTOP
    DEFINE_SIG(STOP);
#endif
}

//@ System
// Various system methods.
// Also initializes ARGS and ENV, and sets include paths
void initSystemLibrary(int argc, const char* argv[], const char* env[]) {
    /*
    ObjString* systemName = copyString("System", 6);
    push(OBJ_VAL(systemName));
    ObjClass* systemClass = newClass(systemName);
    push(OBJ_VAL(systemClass));
    */
    ObjClass* systemClass = defineBuiltinClass("System", vm.objectClass, NULL, true);
    ObjClass* systemMeta = systemClass->obj.klass;

    defineNativeMethod(systemMeta, "time", systemTimeNative);
    defineNativeMethod(systemMeta, "realtime", systemRealtimeNative);
    defineNativeMethod(systemMeta, "sysstats", systemSysStatsNative);
    defineNativeMethod(systemMeta, "exit", systemExitNative);
    defineNativeMethod(systemMeta, "gc", systemGCNative);
    defineNativeMethod(systemMeta, "mem", systemMemNative);
    defineNativeMethod(systemMeta, "backtrace", systemBacktraceNative);
    defineNativeMethod(systemMeta, "reset_stack", systemResetStackNative);
    defineNativeMethod(systemMeta, "show_stack", systemShowStackNative);
    defineNativeMethod(systemMeta, "set_notation", systemSetNotationNative);
    defineNativeMethod(systemMeta, "get_precision", systemGetPrecisionNative);
    defineNativeMethod(systemMeta, "set_precision", systemSetPrecisionNative);
    defineNativeMethod(systemMeta, "debug_print", systemDebugPrintNative);
    defineNativeMethod(systemMeta, "trace", systemTraceNative);
    defineNativeMethod(systemMeta, "strict", systemStrictNative);
    defineNativeMethod(systemMeta, "warn", systemWarnNative);
    defineNativeMethod(systemMeta, "sleep", systemSleepNative);
    defineNativeMethod(systemMeta, "get_includes", systemGetIncludesNative);
    defineNativeMethod(systemMeta, "add_include", systemAddIncludeNative);
    defineNativeMethod(systemMeta, "remove_include", systemRemoveIncludeNative);

    vm.scriptName = NULL;

    vm.includePaths = newArray();

    arrayAppend(vm.includePaths, OBJ_VAL(copyString(".", 1)));
    arrayAppend(vm.includePaths, OBJ_VAL(copyString("./lib", 5)));

    const char* home = getenv("HOME");
    if (home != NULL) {
        char pathBuf[PATH_MAX];

        snprintf(pathBuf, sizeof(pathBuf), "%s/.local/share/slox/lib", home);
        arrayAppend(vm.includePaths, OBJ_VAL(copyString(pathBuf, strlen(pathBuf))));
    
        snprintf(pathBuf, sizeof(pathBuf), "%s/.local/slox/lib", home);
        arrayAppend(vm.includePaths, OBJ_VAL(copyString(pathBuf, strlen(pathBuf))));
    }

    const char* sysLib = "/usr/local/lib/slox";
    arrayAppend(vm.includePaths, OBJ_VAL(copyString(sysLib, strlen(sysLib))));
    sysLib = "/usr/lib64/slox/lib";
    arrayAppend(vm.includePaths, OBJ_VAL(copyString(sysLib, strlen(sysLib))));

    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("slox %s\n", SLOX_VERSION_STRING);
            exit(0);
        } else if (strcmp(argv[i], "-I") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: -I option requires a directory path.\n");
                exit(64);
            }
            const char* path = argv[i + 1];

            arrayAppend(vm.includePaths, OBJ_VAL(copyString(path, strlen(path))));

            i += 2;
        } else if (strcmp(argv[i], "--no-stdlib") == 0 || strcmp(argv[i], "-n") == 0) {
            vm.noStdLib = true;
            i++;
        } else if (strcmp(argv[i], "--trace") == 0 || strcmp(argv[i], "-t") == 0) {
            vm.debugTraceExecution = true;
            i++;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            exit(64);
        }
    }

    if (i < argc) {
        vm.scriptName = argv[i];
        i++;
    }

    const char* exeTarget = (vm.scriptName != NULL) ? vm.scriptName : argv[0];

    ObjString* exeKey = copyString("EXE", 3);
    push(OBJ_VAL(exeKey));
    ObjString* exeVal = copyString(exeTarget, strlen(exeTarget));
    push(OBJ_VAL(exeVal));

    tableSet(&systemClass->fields, exeKey, OBJ_VAL(exeVal));
    pop(); // pop exeVal
    pop(); // pop exeKey

    ObjArray* argsArray = newArray();
    push(OBJ_VAL(argsArray));

    for (int j = i; j < argc; j++) {
        ObjString* argStr = copyString(argv[j], strlen(argv[j]));
        push(OBJ_VAL(argStr));
        arrayAppend(argsArray, OBJ_VAL(argStr));
        pop();
    }
    tableSet(&systemClass->fields, copyString("ARGS", 4), OBJ_VAL(argsArray));

    ObjMap* envMap = newMap();
    push(OBJ_VAL(envMap));

    for (const char **envp = env; *envp != NULL; envp++) {
        const char* entry = *envp;
        const char *sep = strchr(entry, '=');

        if (sep != NULL) {
            int keyLen = (int)(sep - entry);
            int valLen = (int)strlen(sep + 1);

            ObjString* key = copyString(entry, keyLen);
            push(OBJ_VAL(key));
            ObjString* val = copyString(sep + 1, valLen);
            push(OBJ_VAL(val));

            tableSet2(&envMap->items, OBJ_VAL(key), OBJ_VAL(val));
            pop();
            pop();
        }
    }
    tableSet(&systemClass->fields, copyString("ENV", 3), OBJ_VAL(envMap));

    defineClassConstant(systemClass, "Scientific", INT_VAL(1));
    defineClassConstant(systemClass, "Fixed", INT_VAL(2));
    defineClassConstant(systemClass, "Default", INT_VAL(0));
    defineGlobalConstant("_MAJOR_VERSION_", INT_VAL(SLOX_VERSION_MAJOR));
    defineGlobalConstant("_MINOR_VERSION_", INT_VAL(SLOX_VERSION_MINOR));
    defineGlobalConstant("_PATCH_LEVEL_", INT_VAL(SLOX_VERSION_PATCH));
    ObjString* ver = copyString(SLOX_VERSION_STRING, strlen(SLOX_VERSION_STRING));
    push(OBJ_VAL(ver));
    defineGlobalConstant("VERSION_STRING", OBJ_VAL(ver));
    pop();

    //tableSet(&vm.globals, systemName, OBJ_VAL(systemClass));

    pop();
    pop();

    // signal
    ObjClass* signalClass = defineBuiltinClass("Signal", vm.objectClass, NULL, true);
    ObjClass* signalMeta = signalClass->obj.klass;

    defineNativeMethod(signalMeta, "trap", lox_signal_trap);
    defineSignalConstants(signalClass);
}

static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

//@ Base64
//: encode
// Encodes text into base64 code
// Requires:
//   String: input
// Returns:
//   String: encoded text
Value base64EncodeNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Base64.encode() expects a string argument.");
        return NIL_VAL;
    }

    ObjString* str = AS_STRING(args[0]);
    const unsigned char* data = (const unsigned char*)AS_CSTRING(args[0]);
    int len = str->length;

    if (len == 0) {
        return OBJ_VAL(copyString("", 0));
    }

    int out_len = 4 * ((len + 2) / 3);
    char* out = ALLOCATE(char, out_len + 1);

    int j =0;
    for (int i = 0; i < len; i += 3) {
        uint32_t b0 = data[i];
        uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;

        uint32_t triple = (b0 << 16) | (b1 << 8) | b2;

        out[j++] = b64_table[(triple >> 18) & 63];
        out[j++] = b64_table[(triple >> 12) & 63];
        out[j++] = (i + 1 < len) ? b64_table[(triple >> 6) & 63] : '=';
        out[j++] = (i + 2 < len) ? b64_table[triple & 63] : '=';
    }
    out[out_len] = '\0';

    ObjString* result = takeString(out, out_len);
    return OBJ_VAL(result);
}

static const int b64_decode_table[256] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -3, -3, -1, -1, -3, -1, -1, // '\t' (9), '\n' (10), '\r' (13)
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -3, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 62, -1, -1, -1, 63, // ' ' (32), '+' (43), '/' (47)
    52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, -2, -1, -1, // '0'-'9' (48-57), '=' (61)
    -1,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, // 'A'-'O' (65-79)
    15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, -1, // 'P'-'Z' (80-90)
    -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, // 'a'-'o' (97-111)
    41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1, -1, -1, // 'p'-'z' (112-122)
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
};

//@ Base64
//: decode
// Decode a String into original text
// Requires:
//   String: input
// Returns:
//   String: decoded text
Value base64DecodeNative(int argCount, Value* args) {
    if (argCount < 1 || !IS_STRING(args[0])) {
        ARG_OR_TYPE_ERROR(argCount >= 1, "Base64.decode() expects a string argument.");
        return NIL_VAL;
    }

    ObjString* str = AS_STRING(args[0]);
    const char* in = AS_CSTRING(args[0]);
    int inLen = str->length;

    if (inLen == 0) {
        return OBJ_VAL(copyString("", 0));
    }

    if (inLen % 4 != 0) {
        runtimeError("Invalid Base64 string length.");
        return NIL_VAL;
    }

    size_t maxOutLen = (inLen / 4) * 3 + 3;
    char* out = ALLOCATE(char, maxOutLen + 1);

    size_t outLen = 0;
    int group[4];
    int groupSize = 0;

    for (int i = 0; i < inLen; i++) {
        unsigned char c = (unsigned char)in[i];
        int val = b64_decode_table[c];

        if (val == -3) continue;

        if (val == -1) {
            FREE_ARRAY(char, out, maxOutLen + 1);
            runtimeError("Invalid character in Base64 string.");
            return NIL_VAL;
        }

        group[groupSize++] = val;

        if (groupSize == 4) {
            int v0 = group[0];
            int v1 = group[1];
            int v2 = group[2];
            int v3 = group[3];

            if (v0 < 0 || v1 < 0) {
                FREE_ARRAY(char, out, maxOutLen + 1);
                runtimeError("Malformed Base64 padding or sequence.");
                return NIL_VAL;
            }

            uint32_t triple = (v0 << 18) | (v1 << 12) | ((v2 < 0 ? 0 : v2) << 6) | (v3 < 0 ? 0 : v3);

            out[outLen++] = (triple >> 16) & 0xff;

            if (v2 >= 0) {
                out[outLen++] = (triple >> 8) & 0xff;
            }
            if (v3 >= 0) {
                out[outLen++] = triple & 0xff;
            }
            groupSize = 0;
        }
    }

    if (groupSize != 0) {
        FREE_ARRAY(char, out, maxOutLen + 1);
        runtimeError("Truncated Base64 input string.");
        return NIL_VAL;
    }

    out[outLen] = '\0';

    size_t exactCapacity = outLen + 1;
    out = GROW_ARRAY(char, out, maxOutLen + 1, exactCapacity);

    ObjString* result = takeString(out, (int)outLen);
    return OBJ_VAL(result);
}

void initBase64Class() {
    ObjClass* base64Class = defineBuiltinClass("Base64", vm.objectClass, NULL, true);

    /*
    ObjString* base64Name = copyString("Base64", 6);
    push(OBJ_VAL(base64Name));
    ObjClass* base64Class = newClass(base64Name);
    push(OBJ_VAL(base64Class));
    */

    defineNativeMethod(base64Class->obj.klass, "encode", base64EncodeNative);
    defineNativeMethod(base64Class->obj.klass, "decode", base64DecodeNative);

    //tableSet(&vm.globals, base64Name, OBJ_VAL(base64Class));
}

//@ Buffer
//: alloc
// Allocate a Buffer of size bytes
// Requires:
//   Integer: size
// Returns:
//   Buffer: a buffer
Value bufferAllocNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("Buffer.alloc() expects a numeric size argument.");
        return NIL_VAL;
    }

    int64_t sizeVal;
    if (IS_INT(args[0])) {
        sizeVal = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        sizeVal = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("Buffer.alloc() expects a numeric size argument.");
        return NIL_VAL;
    }

    if (sizeVal < 0) {
        runtimeError("Buffer size cannot be negative.");
        return NIL_VAL;
    }

    size_t size = (size_t)sizeVal;
    ObjBuffer* buffer = newBuffer(size);

    if (IS_CLASS(args[-1])) {
        buffer->obj.klass = AS_CLASS(args[-1]);
    } else {
        buffer->obj.klass = vm.bufferClass;
    }

    return OBJ_VAL(buffer);
}

//@ Buffer
//: size
// Get size of Buffer
// Returns:
//   Integer: size of buffer
Value bufferSizeNative(int argCount, Value* args) {
    return INT_VAL(AS_BUFFER(args[-1])->size);
}

//@ Buffer
//: to_string
// Converts a Buffer into a String
// Returns:
//   String: Buffers as a string
Value bufferToStringNative(int argCount, Value* args) {
    ObjBuffer* self = AS_BUFFER(args[-1]);
    return OBJ_VAL(copyString((char*)self->bytes, self->size));
}

//@ Buffer
//: to_array
// Converts a Buffer into an array of bytes
// Returns:
//   Array: byte list
Value bufferToArrayNative(int argCount, Value* args) {
    ObjBuffer* self = AS_BUFFER(args[-1]);
    ObjArray* array = newArray();
    push(OBJ_VAL(array));

    for (size_t i = 0; i < self->size; i++) {
        arrayAppend(array, INT_VAL(self->bytes[i]));
    }
    pop();
    return OBJ_VAL(array);
}

//@ Buffer
//: slice
// Get a slice of bytes as a new buffer
// Returns:
//  Buffer: new buffer
Value bufferSliceNative(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("Buffer.slice() expects an offset and a length.");
        return NIL_VAL;
    }

    ObjBuffer* self = AS_BUFFER(args[-1]);
    int64_t offset;
    int64_t length;

    if (IS_INT(args[0])) {
        offset =  AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        offset = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("Buffer.slice() expects an integer offset value.");
        return NIL_VAL;
    }

    if (IS_INT(args[1])) {
        length =  AS_INT(args[1]);
    } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
        length = (int64_t)AS_FLOAT(args[1]);
    } else {
        TYPE_ERROR("Buffer.slice() expects an integer length value.");
        return NIL_VAL;
    }

    if (offset < 0 || length < 0 || (offset + length) > self->size) {
        runtimeError("Buffer.slice() offset and length is out of bounds.");
        return NIL_VAL;
    }

    ObjBuffer* sliced = newBuffer(length);
    memcpy(sliced->bytes, self->bytes + offset, length);
    return OBJ_VAL(sliced);
    //ObjString* str = copyString((const char*)(self->bytes + offset), length);
    //return OBJ_VAL(str);
}

//@ Buffer
//: fill
// Fill buffer with a value
Value bufferFillNative(int argCount, Value* args) {
    if (argCount < 1) {
        ARG_ERROR("Buffer.fill() expects an integer byte value.");
        return NIL_VAL;
    }

    int64_t fillVal;
    if (IS_INT(args[0])) {
        fillVal =  AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        fillVal = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("Buffer.fill() expects an integer byte value.");
        return NIL_VAL;
    }

    if (fillVal < 0 || fillVal > 255) {
        runtimeError("Buffer fill value must be a byte between 0 and 255.");
        return NIL_VAL;
    }

    ObjBuffer* buf = AS_BUFFER(args[-1]);
    memset(buf->bytes, (uint8_t)fillVal, buf->size);
    return NIL_VAL;
}

//@ Buffer
//: write_uint32
// Write a uint32 value to offset
// Requires:
//   Integer: offset
//   Integer: value
// Returns:
//   Integer: next offset
//
Value bufferWriteUint32Native(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("Buffer.writeUint32() expands an offset and a uint32 value.");
        return NIL_VAL;
    }

    int64_t offsetVal;
    if (IS_INT(args[0])) {
        offsetVal = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        offsetVal = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("Buffer.writeUint64() expects an integer offset as the first argument.");
        return NIL_VAL;
    }

    if (offsetVal < 0) {
        runtimeError("Buffer offset cannot be negative.");
        return NIL_VAL;
    }

    uint64_t val;
    if (IS_INT(args[1])) {
        val = AS_INT(args[1]);
    } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
        val = (int64_t)AS_FLOAT(args[1]);
    } else {
        TYPE_ERROR("Buffer.writeUint64() expects an integer value as the second argument.");
        return NIL_VAL;
    }

    ObjBuffer* buf = AS_BUFFER(args[-1]);
    size_t offset = (size_t)offsetVal;

    if (offset + sizeof(uint32_t) > buf->size) {
        runtimeError("Buffer write out of bounds.");
        return NIL_VAL;
    }

    memcpy(buf->bytes + offset, &val, sizeof(uint32_t));
    return INT_VAL((int64_t)(offset + sizeof(uint32_t)));
}

//@ Buffer
//: write_uint64
// Write a uint64 value to offset
// Requires:
//   Integer: offset
//   Integer: value
// Returns:
//   Integer: next offset
Value bufferWriteUint64Native(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("Buffer.writeUint64() expands an offset and a uint64 value.");
        return NIL_VAL;
    }

    int64_t offsetVal;
    if (IS_INT(args[0])) {
        offsetVal = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        offsetVal = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("Buffer.writeUint64() expects an integer offset as the first argument.");
        return NIL_VAL;
    }

    if (offsetVal < 0) {
        runtimeError("Buffer offset cannot be negative.");
        return NIL_VAL;
    }

    uint64_t val;
    if (IS_INT(args[1])) {
        val = AS_INT(args[1]);
    } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
        val = (int64_t)AS_FLOAT(args[1]);
    } else {
        TYPE_ERROR("Buffer.writeUint64() expects an integer value as the second argument.");
        return NIL_VAL;
    }

    ObjBuffer* buf = AS_BUFFER(args[-1]);
    size_t offset = (size_t)offsetVal;

    if (offset + sizeof(uint64_t) > buf->size) {
        runtimeError("Buffer write out of bounds.");
        return NIL_VAL;
    }

    memcpy(buf->bytes + offset, &val, sizeof(uint64_t));
    return INT_VAL((int64_t)(offset + sizeof(uint64_t)));
}

//@ Buffer
//: write_uint8
// Write uint8 value to offset
// Returns:
//   Integer: next offset
Value bufferWriteUint8Native(int argCount, Value* args) {
    if (argCount < 2) {
        ARG_ERROR("Buffer.writeUint8() expects an offset and a byte value.");
        return NIL_VAL;
    }

    int64_t offsetVal;
    if (IS_INT(args[0])) {
        offsetVal = AS_INT(args[0]);
    } else if (IS_FLOAT(args[0]) && isExactInteger(AS_FLOAT(args[0]))) {
        offsetVal = (int64_t)AS_FLOAT(args[0]);
    } else {
        TYPE_ERROR("Buffer.writeUint8() expects an integer offset as the first argument.");
        return NIL_VAL;
    }

    if (offsetVal < 0) {
        runtimeError("Buffer offset cannot be negative.");
        return NIL_VAL;
    }

    int64_t rawVal;
    if (IS_INT(args[1])) {
        rawVal = AS_INT(args[1]);
    } else if (IS_FLOAT(args[1]) && isExactInteger(AS_FLOAT(args[1]))) {
        rawVal = (int64_t)AS_FLOAT(args[1]);
    } else {
        TYPE_ERROR("Buffer.writeUint8() expects an integer byte value as the second argument.");
        return NIL_VAL;
    }

    if (rawVal < 0 || rawVal > 255) {
        runtimeError("Value out of uint8 range (0-255).");
        return NIL_VAL;
    }

    ObjBuffer* buf = AS_BUFFER(args[-1]);
    size_t offset = (size_t)offsetVal;

    if (offset >= buf->size) {
        runtimeError("Buffer write out of bounds.");
        return NIL_VAL;
    }

    buf->bytes[offset] = (uint8_t)rawVal;

    return INT_VAL((int64_t)(offset + 1));
}

//@ Buffer
//: get_ptr
// Return ptr value as String
// Returns:
//   String: pointer value
Value bufferWriteGetPtrNative(int argCount, Value* args) {
    ObjBuffer* buf = AS_BUFFER(args[-1]);
    void* ptr = buf->bytes;
    return OBJ_VAL(copyString((char*)&ptr, sizeof(void*)));
}

void initBufferClass() {
    vm.bufferClass = defineBuiltinClass("Buffer", vm.objectClass, &vm.bufferMetaClass, true);

    defineNativeMethod(vm.bufferMetaClass, "alloc", bufferAllocNative);

    /*
    ObjString* bufferStr = copyString("Buffer", 6);
    push(OBJ_VAL(bufferStr));
    vm.bufferClass = newClass(bufferStr);
    tableSet(&vm.globals, bufferStr, OBJ_VAL(vm.bufferClass));
    */

    defineNativeMethod(vm.bufferClass, "size", bufferSizeNative);
    defineNativeMethod(vm.bufferClass, "fill", bufferFillNative);
    defineNativeMethod(vm.bufferClass, "slice", bufferSliceNative);
    defineNativeMethod(vm.bufferClass, "to_string", bufferToStringNative);
    defineNativeMethod(vm.bufferClass, "to_array", bufferToArrayNative);
    defineNativeMethod(vm.bufferClass, "write_uint64", bufferWriteUint64Native);
    defineNativeMethod(vm.bufferClass, "write_uint32", bufferWriteUint32Native);
    defineNativeMethod(vm.bufferClass, "write_uint8", bufferWriteUint8Native);
    defineNativeMethod(vm.bufferClass, "get_ptr", bufferWriteGetPtrNative);
}

//@ Error
// Error class for throwing errors and raising exceptions
// Required args:
//   None
// Optional args:
//   message: String

Value errorCallHandler(int argCount, Value* args) {
    ObjClass* errorClass = NULL;
    if (IS_CLASS(args[-1])) {
        errorClass = AS_CLASS(args[-1]);
    } else {
        Value errorClassVal;
        ObjString* className = copyString("Error", 5);
        push(OBJ_VAL(className));

        if (tableGet(&vm.globals, className, &errorClassVal) && IS_CLASS(errorClassVal)) {
            errorClass = AS_CLASS(errorClassVal);
        }
        pop(); // className
    }

    if (errorClass == NULL) {
        runtimeError("Could not resolve 'Error' class.");
        return NIL_VAL;
    }

    ObjInstance* instance = newInstance(errorClass);
    push(OBJ_VAL(instance));
    ObjString* messageStr = copyString("message", 7);
    push(OBJ_VAL(messageStr));

    if (argCount > 0 && IS_STRING(args[0])) {
        tableSet(&instance->fields, messageStr, args[0]);
    }
    pop(); // messageStr
    pop(); // instance

    return OBJ_VAL(instance);
}

void initErrorClass() {
    // 1. creates class + metaclass, handles superclass wiring, gc protection
    ObjClass* errorClass = defineBuiltinClass("Error", NULL, NULL, true);
    vm.errorClass = errorClass;

    // 2. configure class specific handlers
    errorClass->callHandler = errorCallHandler;

    // 3. builtin subtypes. They inherit Error so catch (Error e) keeps working.
#define DEFINE_ERROR_SUBCLASS(field, name) \
    (field) = defineBuiltinClass((name), errorClass, NULL, true); \
    (field)->callHandler = errorCallHandler

    DEFINE_ERROR_SUBCLASS(vm.typeErrorClass, "TypeError");
    DEFINE_ERROR_SUBCLASS(vm.argumentErrorClass, "ArgumentError");
    DEFINE_ERROR_SUBCLASS(vm.loadErrorClass, "LoadError");
    DEFINE_ERROR_SUBCLASS(vm.regexErrorClass, "RegexError");
    DEFINE_ERROR_SUBCLASS(vm.systemErrorClass, "SystemError");
    DEFINE_ERROR_SUBCLASS(vm.syntaxErrorClass, "SyntaxError");
    DEFINE_ERROR_SUBCLASS(vm.nameErrorClass, "NameError");

#undef DEFINE_ERROR_SUBCLASS
}

Value nilClassCallHandler(int argCount, Value* args) {
    (void)argCount;
    (void)args;
    return NIL_VAL;
}

Value boolClassCallHandler(int argCount, Value* args) {
    if (argCount < 1) return BOOL_VAL(false);
    return BOOL_VAL(isTruthy(args[0]));
}

Value integerClassCallHandler(int argCount, Value* args) {
    if (argCount < 1) return INT_VAL(0);

    Value arg = args[0];

    if (IS_INT(arg)) {
        return arg;
    }

    if (IS_FLOAT(arg)) {
        double f = AS_FLOAT(arg);
        if (f >= (double)INT64_MIN && f <= (double)INT64_MAX) {
            return INT_VAL((int64_t)f);
        }
        return NIL_VAL;
    }

    if (IS_STRING(arg)) {
        const char* str = AS_CSTRING(arg);

        while (*str == ' ' || *str == '\t' || *str == '\n' || *str == '\r') {
            str++;
        }

        if (*str == '\0') return NIL_VAL;

        char* end;
        errno = 0;
        int64_t val = strtoll(str, &end, 10);

        // overflow/underflow or no digits
        if (errno == ERANGE) {
            return NIL_VAL;
        }

        if (end == str) {
            return NIL_VAL;
        }

        while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') {
            end++;
        }

        if (*end != '\0') {
            return NIL_VAL;
        }

        return INT_VAL(val);
    }

    if (IS_BOOL(arg)) {
        return INT_VAL(AS_BOOL(arg) ? 1 : 0);
    }

    return NIL_VAL;
}

Value floatClassCallHandler(int argCount, Value* args) {
    if (argCount < 1) return FLOAT_VAL(0.0);

    return valueToFloat(args[0]);
}

Value numberClassCallHandler(int argCount, Value* args) {
    runtimeError("Cannot instantiate abstract class 'Number'. Use Int() or Float() instead.");
    return NIL_VAL;
}

ObjClass* defineBuiltinClass(const char* name, ObjClass* superclass, ObjClass** metaOut, bool isGlobal) {
    ObjClass* realSuper = (superclass != NULL) ? superclass : vm.objectClass;
    ObjClass* metaSuper = (superclass != NULL) ? superclass->obj.klass : vm.classClass;

    // 1. create string names -> stack slot 0
    ObjString* className = copyString(name, (int)strlen(name));
    push(OBJ_VAL(className));

    // 2. allocate metaclass -> stack slot 1
    char metaBuf[128];
    snprintf(metaBuf, sizeof(metaBuf), "%sMeta", name);
    ObjString* metaName = copyString(metaBuf, (int)strlen(metaBuf));
    push(OBJ_VAL(metaName));

    // 3. allocate metaclass -> stack slot 2
    ObjClass* meta = allocateRawClass(metaName);
    push(OBJ_VAL(meta));
    meta->obj.klass = vm.classMetaClass;
    meta->superclass = metaSuper;

    // 3. allocate class -> stack slot 3
    ObjClass* klass = allocateRawClass(className);
    push(OBJ_VAL(klass));
    klass->obj.klass = meta;
    klass->superclass = realSuper;

    if (isGlobal) {
        tableSet(&vm.globals, className, OBJ_VAL(klass));
    }

    popn(4);

    vmAnchor(klass);
    vmAnchor(meta);

    if (metaOut != NULL) *metaOut = meta;
    return klass;
}
