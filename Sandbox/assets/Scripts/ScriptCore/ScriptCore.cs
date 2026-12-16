#nullable enable
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text.Json;

namespace CCEngine
{
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class RangeAttribute : Attribute
    {
        public float Min { get; }
        public float Max { get; }

        public RangeAttribute(float min, float max)
        {
            Min = min;
            Max = max;
        }
    }

    [AttributeUsage(AttributeTargets.Field)]
    public sealed class DragAttribute : Attribute
    {
        public float Speed { get; }
        public DragAttribute(float speed = 0.1f) => Speed = speed;
    }

    [AttributeUsage(AttributeTargets.Field)]
    public sealed class StepAttribute : Attribute
    {
        public float Value { get; }
        public StepAttribute(float value = 1.0f) => Value = value;
    }

    [AttributeUsage(AttributeTargets.Field)]
    public sealed class ReadOnlyAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Field)]
    public sealed class AssetReferenceAttribute : Attribute
    {
        public string AssetType { get; }
        public AssetReferenceAttribute(string assetType = "Any") => AssetType = assetType;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Vector3
    {
        public float X;
        public float Y;
        public float Z;

        public Vector3(float x, float y, float z)
        {
            X = x;
            Y = y;
            Z = z;
        }

        public static Vector3 operator +(Vector3 left, Vector3 right)
            => new(left.X + right.X, left.Y + right.Y, left.Z + right.Z);

        public static Vector3 operator *(Vector3 value, float scalar)
            => new(value.X * scalar, value.Y * scalar, value.Z * scalar);
    }

    public enum IKGoal { LeftHand = 0, RightHand = 1, LeftFoot = 2, RightFoot = 3 }

    public abstract class GameScript
    {
        internal uint EntityID { get; set; } = uint.MaxValue;

        public Vector3 Translation
        {
            get => Internal.NativeApi.GetTranslation(EntityID);
            set => Internal.NativeApi.SetTranslation(EntityID, value);
        }

        public void Log(string message) => Debug.Log(message);

        // 위치는 월드 좌표가 아니라 모델 로컬 좌표다. OnAnimatorIK 안에서 현재 레이어 목표만 지정한다.
        protected void SetIKPosition(IKGoal goal, Vector3 modelPosition, float weight = 1.0f)
            => Internal.NativeApi.SetIKPosition(EntityID, goal, modelPosition, weight);

        // 오일러 각도가 아닌 모델 기준 쿼터니언이다. 위치 목표와 독립된 가중치를 사용한다.
        protected void SetIKRotation(IKGoal goal, System.Numerics.Quaternion modelRotation, float weight = 1.0f)
            => Internal.NativeApi.SetIKRotation(EntityID, goal, modelRotation, weight);

        protected virtual void Awake() => OnCreate();
        protected virtual void OnEnable() { }
        protected virtual void Start() { }
        protected virtual void FixedUpdate(float deltaTime) { }
        protected virtual void Update(float deltaTime) => OnUpdate(deltaTime);
        protected virtual void LateUpdate(float deltaTime) { }
        protected virtual void OnDisable() { }
        protected virtual void OnCreate() { }
        protected virtual void OnUpdate(float deltaTime) { }
        protected virtual void OnDestroy() { }
        protected virtual void OnCollisionEnter2D(uint otherEntityID) { }
        protected virtual void OnCollisionStay2D(uint otherEntityID) { }
        protected virtual void OnCollisionExit2D(uint otherEntityID) { }
        protected virtual void OnTriggerEnter2D(uint otherEntityID) { }
        protected virtual void OnTriggerStay2D(uint otherEntityID) { }
        protected virtual void OnTriggerExit2D(uint otherEntityID) { }
        protected virtual void OnCollisionEnter3D(uint otherEntityID) { }
        protected virtual void OnCollisionStay3D(uint otherEntityID) { }
        protected virtual void OnCollisionExit3D(uint otherEntityID) { }
        protected virtual void OnTriggerEnter3D(uint otherEntityID) { }
        protected virtual void OnTriggerStay3D(uint otherEntityID) { }
        protected virtual void OnTriggerExit3D(uint otherEntityID) { }
        protected virtual void OnAnimationEvent(string eventName, string argument) { }
        protected virtual void OnAnimatorIK(int layerIndex) { }

        internal void InvokeAwake() => Awake();
        internal void InvokeOnEnable() => OnEnable();
        internal void InvokeStart() => Start();
        internal void InvokeFixedUpdate(float deltaTime) => FixedUpdate(deltaTime);
        internal void InvokeUpdate(float deltaTime) => Update(deltaTime);
        internal void InvokeLateUpdate(float deltaTime) => LateUpdate(deltaTime);
        internal void InvokeOnDisable() => OnDisable();
        internal void InvokeDestroy() => OnDestroy();
        internal void InvokeAnimatorIK(int layerIndex) => OnAnimatorIK(layerIndex);
        internal void InvokePhysicsEvent(int eventType, uint otherEntityID)
        {
            // 네이티브 물리 큐가 전달한 이벤트 번호를 사용자 스크립트의 가상 메서드로 바꿔 호출한다.
            // 이렇게 두면 엔진 쪽 이벤트 순서와 C# 작성 방식이 서로 느슨하게 분리된다.
            switch (eventType)
            {
                case 0: OnCollisionEnter2D(otherEntityID); break;
                case 1: OnCollisionStay2D(otherEntityID); break;
                case 2: OnCollisionExit2D(otherEntityID); break;
                case 3: OnTriggerEnter2D(otherEntityID); break;
                case 4: OnTriggerStay2D(otherEntityID); break;
                case 5: OnTriggerExit2D(otherEntityID); break;
                case 6: OnCollisionEnter3D(otherEntityID); break;
                case 7: OnCollisionStay3D(otherEntityID); break;
                case 8: OnCollisionExit3D(otherEntityID); break;
                case 9: OnTriggerEnter3D(otherEntityID); break;
                case 10: OnTriggerStay3D(otherEntityID); break;
                case 11: OnTriggerExit3D(otherEntityID); break;
            }
        }

        internal void InvokeAnimationEvent(string eventName, string argument)
        {
            OnAnimationEvent(eventName, argument);
        }
    }

    public enum KeyCode
    {
        Backspace = 8, Tab = 9, Return = 13, Shift = 16, Control = 17, Alt = 18,
        Escape = 27, Space = 32, PageUp = 33, PageDown = 34, End = 35, Home = 36,
        LeftArrow = 37, UpArrow = 38, RightArrow = 39, DownArrow = 40, Insert = 45, Delete = 46,
        Alpha0 = 48, Alpha1, Alpha2, Alpha3, Alpha4, Alpha5, Alpha6, Alpha7, Alpha8, Alpha9,
        A = 65, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
        F1 = 112, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12
    }

    public static class Input
    {
        // Down/Up은 렌더 프레임 기준이다. 같은 프레임의 여러 스크립트에서 읽어도 소모되지 않는다.
        // 포커스를 잃으면 Held가 해제되고 Up이 한 프레임 전달된다.
        public static bool GetKey(KeyCode key) => Internal.NativeApi.ReadKey(key, 0);
        public static bool GetKeyDown(KeyCode key) => Internal.NativeApi.ReadKey(key, 1);
        public static bool GetKeyUp(KeyCode key) => Internal.NativeApi.ReadKey(key, 2);
    }

    // 엔진 내부 로그와 구분하기 위해 네이티브 쪽에서 [C#] 접두어를 붙인다.
    public static class Debug
    {
        public static void Log(string message) => Internal.NativeApi.Log(message, Internal.NativeLogLevel.Info);
        public static void Warn(string message) => Internal.NativeApi.Log(message, Internal.NativeLogLevel.Warning);
        public static void Error(string message) => Internal.NativeApi.Log(message, Internal.NativeLogLevel.Error);
    }
}

namespace CCEngine.Internal
{
    internal enum NativeLogLevel
    {
        Info = 0,
        Warning = 1,
        Error = 2
    }

    internal static unsafe class NativeApi
    {
        private static delegate* unmanaged[Cdecl]<uint, float*, float*, float*, int> s_GetTranslation;
        private static delegate* unmanaged[Cdecl]<uint, float, float, float, void> s_SetTranslation;
        private static delegate* unmanaged[Cdecl]<byte*, int, void> s_Log;
        private static delegate* unmanaged[Cdecl]<int, int, int> s_ReadKey;
        private static delegate* unmanaged[Cdecl]<uint, int, float, float, float, float, int> s_SetIKPosition;
        private static delegate* unmanaged[Cdecl]<uint, int, float, float, float, float, float, int> s_SetIKRotation;
        internal static void BindIKRotation(nint callback)
            => s_SetIKRotation = (delegate* unmanaged[Cdecl]<uint, int, float, float, float, float, float, int>)callback;
        internal static void SetIKRotation(uint owner, CCEngine.IKGoal goal, System.Numerics.Quaternion rotation, float weight)
        {
            if (s_SetIKRotation == null || s_SetIKRotation(owner, (int)goal, rotation.X, rotation.Y, rotation.Z, rotation.W, weight) == 0)
                throw new InvalidOperationException("SetIKRotation requires OnAnimatorIK on the owning script thread, a valid goal, nonzero finite quaternion and finite weight.");
        }
        internal static void BindIK(nint callback)
            => s_SetIKPosition = (delegate* unmanaged[Cdecl]<uint, int, float, float, float, float, int>)callback;
        internal static void SetIKPosition(uint owner, CCEngine.IKGoal goal, CCEngine.Vector3 position, float weight)
        {
            if (s_SetIKPosition == null || s_SetIKPosition(owner, (int)goal, position.X, position.Y, position.Z, weight) == 0)
                throw new InvalidOperationException("SetIKPosition requires OnAnimatorIK on the owning script thread, a valid goal and finite model-space coordinates/weight.");
        }

        internal static void BindKeyboard(nint readKey)
            => s_ReadKey = (delegate* unmanaged[Cdecl]<int, int, int>)readKey;

        internal static bool ReadKey(CCEngine.KeyCode key, int query)
            => s_ReadKey != null && s_ReadKey((int)key, query) != 0;

        internal static void Bind(nint getTranslation, nint setTranslation, nint log)
        {
            s_GetTranslation = (delegate* unmanaged[Cdecl]<uint, float*, float*, float*, int>)getTranslation;
            s_SetTranslation = (delegate* unmanaged[Cdecl]<uint, float, float, float, void>)setTranslation;
            s_Log = (delegate* unmanaged[Cdecl]<byte*, int, void>)log;
        }

        internal static CCEngine.Vector3 GetTranslation(uint entityID)
        {
            float x = 0, y = 0, z = 0;
            if (s_GetTranslation == null || s_GetTranslation(entityID, &x, &y, &z) == 0)
                throw new InvalidOperationException($"Translation target is unavailable (entity {entityID}). Use Transform access after Awake, not in the constructor.");
            return new CCEngine.Vector3(x, y, z);
        }

        internal static void SetTranslation(uint entityID, CCEngine.Vector3 value)
        {
            if (!float.IsFinite(value.X) || !float.IsFinite(value.Y) || !float.IsFinite(value.Z))
                throw new ArgumentOutOfRangeException(nameof(value), "Translation must contain finite coordinates.");
            GetTranslation(entityID);
            if (s_SetTranslation == null)
                throw new InvalidOperationException("Translation native binding is unavailable.");
            s_SetTranslation(entityID, value.X, value.Y, value.Z);
        }

        internal static void Log(string message, NativeLogLevel level = NativeLogLevel.Info)
        {
            // C# 문자열은 관리 메모리에 있으므로 네이티브로 넘기기 전에 UTF-8 바이트로 고정한다.
            // 로그 레벨을 같이 넘겨야 Console 패널에서 Info, Warning, Error 색을 다르게 표시할 수 있다.
            byte[] utf8 = System.Text.Encoding.UTF8.GetBytes(message + '\0');
            fixed (byte* text = utf8)
                s_Log(text, (int)level);
        }
    }

    internal sealed class GameAssemblyLoadContext : AssemblyLoadContext
    {
        internal GameAssemblyLoadContext() : base("CCEngine.GameScripts", isCollectible: true) { }

        protected override Assembly? Load(AssemblyName assemblyName)
        {
            // 게임 어셈블리가 참조하는 ScriptCore는 현재 호스트가 실행 중인 어셈블리와 같은 인스턴스를 돌려준다.
            // 별도로 다시 로드하면 GameScript 이름이 같아도 CLR에서는 서로 다른 형식으로 판단한다.
            if (assemblyName.Name == "CCEngine.ScriptCore")
                return typeof(CCEngine.GameScript).Assembly;
            return null;
        }
    }

    internal static unsafe class ScriptHost
    {
        private sealed class ScriptInstanceState
        {
            internal CCEngine.GameScript Instance;
            internal bool Faulted;
            internal bool DestroyCalled;

            internal ScriptInstanceState(CCEngine.GameScript instance)
            {
                Instance = instance;
            }
        }

        private static readonly Dictionary<uint, ScriptInstanceState> s_Instances = new();
        private static GameAssemblyLoadContext? s_LoadContext;
        private static Assembly? s_GameAssembly;

        private static void ReportFault(uint entityID, ScriptInstanceState state, string callback, Exception exception)
        {
            // 실패한 스크립트만 중지한다. 다른 오브젝트의 Update까지 멈추거나 같은 오류를 매 프레임 쌓지 않는다.
            state.Faulted = true;
            NativeApi.Log($"{state.Instance.GetType().FullName} (entity {entityID}, {callback}) suspended until Play restarts: {exception}", NativeLogLevel.Error);
        }

        // 기존 초기화 함수의 인자를 바꾸지 않고 버전이 명시된 진입점으로 ABI 불일치를 검출한다.
        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int BindKeyboardInputV1(nint readKey)
        {
            NativeApi.BindKeyboard(readKey);
            return readKey != 0 ? 1 : 0;
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int Initialize(nint getTranslation, nint setTranslation, nint log, nint assemblyPath)
        {
            try
            {
                NativeApi.Bind(getTranslation, setTranslation, log);
                string? path = Marshal.PtrToStringUni(assemblyPath);
                if (string.IsNullOrWhiteSpace(path))
                    return -1;

                s_LoadContext = new GameAssemblyLoadContext();
                s_GameAssembly = s_LoadContext.LoadFromAssemblyPath(path);
                return 0;
            }
            catch (Exception exception)
            {
                NativeApi.Log(exception.ToString());
                return -1;
            }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int CreateInstance(uint entityID, nint className, nint fieldJson)
        {
            try
            {
                string? name = Marshal.PtrToStringUTF8(className);
                string? overridesJson = Marshal.PtrToStringUTF8(fieldJson);
                Type? type = s_GameAssembly?.GetType(name ?? string.Empty, throwOnError: false);
                if (type == null || type.IsAbstract || !typeof(CCEngine.GameScript).IsAssignableFrom(type))
                {
                    NativeApi.Log($"Script class not found (entity {entityID}): {name}", NativeLogLevel.Error);
                    if (s_GameAssembly != null)
                    {
                        foreach (Type availableType in s_GameAssembly.GetTypes())
                            NativeApi.Log($"Available script type: {availableType.FullName}");
                    }
                    return -1;
                }

                if (Activator.CreateInstance(type) is not CCEngine.GameScript instance)
                    return -1;

                instance.EntityID = entityID;
                ApplyFieldOverrides(instance, overridesJson);
                // 필드 복원이 실패한 인스턴스는 실행 테이블에 등록하지 않는다.
                // 그렇지 않으면 생성 실패로 반환한 객체가 종료 콜백을 받거나 다음 시도에 남는다.
                s_Instances[entityID] = new ScriptInstanceState(instance);
                return 0;
            }
            catch (Exception exception)
            {
                NativeApi.Log($"CreateInstance failed (entity {entityID}): {exception}", NativeLogLevel.Error);
                return -1;
            }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static void DestroyInstance(uint entityID)
        {
            // OnDestroy 호출 순서는 네이티브 Scene이 관리한다.
            // 여기서는 관리 객체를 테이블에서 제거만 해야 같은 이벤트가 두 번 호출되지 않는다.
            s_Instances.Remove(entityID);
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static void InvokeLifecycleInstance(uint entityID, int eventType, float deltaTime)
        {
            if (!s_Instances.TryGetValue(entityID, out ScriptInstanceState? state))
                return;

            if (state.DestroyCalled || (state.Faulted && eventType != 6 && eventType != 7))
                return;
            if (eventType == 7)
                state.DestroyCalled = true;

            try
            {
                // 네이티브 쪽이 라이프사이클 순서를 관리한다.
                // C#은 전달받은 이벤트 번호를 실제 사용자 메서드 호출로만 바꾼다.
                switch (eventType)
                {
                    case 0: state.Instance.InvokeAwake(); break;
                    case 1: state.Instance.InvokeOnEnable(); break;
                    case 2: state.Instance.InvokeStart(); break;
                    case 3: state.Instance.InvokeFixedUpdate(deltaTime); break;
                    case 4: state.Instance.InvokeUpdate(deltaTime); break;
                    case 5: state.Instance.InvokeLateUpdate(deltaTime); break;
                    case 6: state.Instance.InvokeOnDisable(); break;
                    case 7: state.Instance.InvokeDestroy(); break;
                }
            }
            catch (Exception exception)
            {
                string callback = eventType switch
                {
                    0 => "Awake", 1 => "OnEnable", 2 => "Start", 3 => "FixedUpdate",
                    4 => "Update", 5 => "LateUpdate", 6 => "OnDisable", 7 => "OnDestroy",
                    _ => $"Lifecycle {eventType}"
                };
                ReportFault(entityID, state, callback, exception);
            }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static void InvokePhysicsEventInstance(uint entityID, int eventType, uint otherEntityID)
        {
            if (!s_Instances.TryGetValue(entityID, out ScriptInstanceState? state))
                return;
            if (state.Faulted || state.DestroyCalled)
                return;

            try { state.Instance.InvokePhysicsEvent(eventType, otherEntityID); }
            catch (Exception exception) { ReportFault(entityID, state, $"Physics {eventType}, other {otherEntityID}", exception); }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static void InvokeAnimationEventInstance(uint entityID, nint functionName, nint stringArgument)
        {
            if (!s_Instances.TryGetValue(entityID, out ScriptInstanceState? state))
                return;
            if (state.Faulted || state.DestroyCalled)
                return;

            try
            {
                string eventName = Marshal.PtrToStringUTF8(functionName) ?? string.Empty;
                string argument = Marshal.PtrToStringUTF8(stringArgument) ?? string.Empty;
                InvokeNamedAnimationEvent(state.Instance, eventName, argument);
            }
            catch (Exception exception) { ReportFault(entityID, state, "AnimationEvent", exception); }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int InvokeAnimatorIKV1(uint entityID, int layerIndex)
        {
            if (!s_Instances.TryGetValue(entityID, out ScriptInstanceState? state) || state.Faulted || state.DestroyCalled)
                return 0;
            try { state.Instance.InvokeAnimatorIK(layerIndex); return 1; }
            catch (Exception exception) { ReportFault(entityID, state, $"OnAnimatorIK layer {layerIndex}", exception); return -1; }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int BindIKPositionV1(nint callback)
        {
            NativeApi.BindIK(callback);
            return callback != 0 ? 1 : 0;
        }

        [UnmanagedCallersOnly]
        public static int BindIKRotationV1(nint callback)
        {
            NativeApi.BindIKRotation(callback);
            return callback != 0 ? 1 : 0;
        }

        private static void InvokeNamedAnimationEvent(CCEngine.GameScript instance, string eventName, string argument)
        {
            if (string.IsNullOrWhiteSpace(eventName) || eventName == "OnAnimationEvent")
            {
                instance.InvokeAnimationEvent(eventName, argument);
                return;
            }

            // Animation Event는 사용자가 마커마다 함수 이름을 적는 기능이다.
            // 인자 개수가 0, 1, 2개인 메서드를 허용해 작은 테스트 스크립트부터 확장형 스크립트까지 같은 규칙으로 부른다.
            MethodInfo? method = instance.GetType().GetMethod(eventName, BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
            if (method == null)
            {
                instance.InvokeAnimationEvent(eventName, argument);
                return;
            }

            ParameterInfo[] parameters = method.GetParameters();
            if (parameters.Length == 0)
                method.Invoke(instance, null);
            else if (parameters.Length == 1 && parameters[0].ParameterType == typeof(string))
                method.Invoke(instance, new object[] { argument });
            else if (parameters.Length == 2 && parameters[0].ParameterType == typeof(string) && parameters[1].ParameterType == typeof(string))
                method.Invoke(instance, new object[] { eventName, argument });
            else
                instance.InvokeAnimationEvent(eventName, argument);
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static void UpdateInstance(uint entityID, float deltaTime)
        {
            if (!s_Instances.TryGetValue(entityID, out ScriptInstanceState? state))
                return;
            if (state.Faulted || state.DestroyCalled)
                return;

            try { state.Instance.InvokeUpdate(deltaTime); }
            catch (Exception exception) { ReportFault(entityID, state, "Update", exception); }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static void Shutdown()
        {
            foreach (var entry in s_Instances)
            {
                ScriptInstanceState state = entry.Value;
                if (state.DestroyCalled) continue;
                state.DestroyCalled = true;
                try { state.Instance.InvokeDestroy(); }
                catch (Exception exception) { ReportFault(entry.Key, state, "OnDestroy", exception); }
            }
            s_Instances.Clear();
            s_GameAssembly = null;
            s_LoadContext?.Unload();
            s_LoadContext = null;
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int SetInstanceFieldV1(uint entityID, nint className, nint fieldJson)
        {
            try
            {
                if (!s_Instances.TryGetValue(entityID, out ScriptInstanceState? state) || state.DestroyCalled || state.Faulted)
                    throw new InvalidOperationException("Script instance is missing or suspended. Restart Play after fixing the error.");
                if (state.Instance.GetType().FullName != Marshal.PtrToStringUTF8(className))
                    throw new InvalidOperationException("The attached script type differs from the running instance. Restart Play.");
                string? json = Marshal.PtrToStringUTF8(fieldJson);
                using JsonDocument document = JsonDocument.Parse(json ?? "");
                if (document.RootElement.ValueKind != JsonValueKind.Object)
                    throw new ArgumentException("Expected a single field object.");
                var properties = document.RootElement.EnumerateObject();
                if (!properties.MoveNext()) throw new ArgumentException("Missing field.");
                JsonProperty property = properties.Current;
                if (properties.MoveNext()) throw new ArgumentException("Only one field may be edited at a time.");
                FieldInfo? field = state.Instance.GetType().GetField(property.Name, BindingFlags.Instance | BindingFlags.Public);
                if (field == null || field.IsInitOnly || field.IsLiteral || field.IsDefined(typeof(CCEngine.ReadOnlyAttribute)))
                    throw new InvalidOperationException($"Field {property.Name} is missing or read-only.");
                ApplyFieldOverrides(state.Instance, json, strict: true);
                return 0;
            }
            catch (Exception exception)
            {
                // 사용자 입력 실패는 실행 오류가 아니다. 기존 인스턴스를 중지하거나 생명주기를 다시 호출하지 않는다.
                NativeApi.Log($"Field edit rejected (entity {entityID}): {exception}", NativeLogLevel.Error);
                return -1;
            }
        }

        private static void ApplyFieldOverrides(CCEngine.GameScript instance, string? json, bool strict = false)
        {
            if (string.IsNullOrWhiteSpace(json))
                return;

            using JsonDocument document = JsonDocument.Parse(json);
            if (document.RootElement.ValueKind != JsonValueKind.Object)
                return;

            Type type = instance.GetType();
            foreach (JsonProperty property in document.RootElement.EnumerateObject())
            {
                FieldInfo? field = type.GetField(property.Name, BindingFlags.Instance | BindingFlags.Public);
                if (field == null || field.IsInitOnly || field.IsLiteral)
                {
                    if (strict) throw new InvalidOperationException($"Cannot edit field {property.Name}.");
                    continue;
                }

                // 저장 파일에는 문자열로 보관하지만 실제 스크립트에는 필드 타입에 맞춰 다시 넣는다.
                if (field.FieldType == typeof(float) && property.Value.TryGetSingle(out float floatValue))
                {
                    if (!float.IsFinite(floatValue)) throw new ArgumentOutOfRangeException(property.Name);
                    field.SetValue(instance, floatValue);
                }
                else if (field.FieldType == typeof(int) && property.Value.TryGetInt32(out int intValue))
                    field.SetValue(instance, intValue);
                else if (field.FieldType == typeof(bool) && property.Value.ValueKind is JsonValueKind.True or JsonValueKind.False)
                    field.SetValue(instance, property.Value.GetBoolean());
                else if (field.FieldType == typeof(string))
                    field.SetValue(instance, property.Value.GetString() ?? string.Empty);
                else if (field.FieldType == typeof(CCEngine.Vector3) && property.Value.ValueKind == JsonValueKind.Object)
                {
                    float x = property.Value.TryGetProperty("X", out JsonElement xElement) && xElement.TryGetSingle(out float xv) ? xv : 0.0f;
                    float y = property.Value.TryGetProperty("Y", out JsonElement yElement) && yElement.TryGetSingle(out float yv) ? yv : 0.0f;
                    float z = property.Value.TryGetProperty("Z", out JsonElement zElement) && zElement.TryGetSingle(out float zv) ? zv : 0.0f;
                    if (!float.IsFinite(x) || !float.IsFinite(y) || !float.IsFinite(z))
                        throw new ArgumentOutOfRangeException(property.Name);
                    field.SetValue(instance, new CCEngine.Vector3(x, y, z));
                }
                else if (strict)
                    throw new InvalidOperationException($"Unsupported value for field {property.Name}.");
            }
        }
    }
}
