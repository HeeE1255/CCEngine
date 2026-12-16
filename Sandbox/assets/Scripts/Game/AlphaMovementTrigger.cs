using CCEngine;

namespace Game
{
    public sealed class AlphaMovementTrigger : GameScript
    {
        public float Speed = 2.0f;
        private bool _completed;

        protected override void Awake()
        {
            _completed = false;
            Debug.Log($"Alpha movement ready. Restored Speed={Speed}");
        }

        protected override void Update(float deltaTime)
        {
            if (_completed) return;
            float x = (Input.GetKey(KeyCode.D) ? 1.0f : 0.0f) - (Input.GetKey(KeyCode.A) ? 1.0f : 0.0f);
            float z = (Input.GetKey(KeyCode.W) ? 1.0f : 0.0f) - (Input.GetKey(KeyCode.S) ? 1.0f : 0.0f);
            // 대각선 입력에서도 이동 속도를 유지한다. Kinematic 몸체는 다음 물리 tick에 이 위치를 받는다.
            float length = System.MathF.Sqrt(x * x + z * z);
            if (length > 0.0f)
                Translation += new Vector3(x / length, 0.0f, z / length) * Speed * deltaTime;
        }

        protected override void OnTriggerEnter3D(uint otherEntityID)
        {
            if (_completed) return;
            _completed = true;
            Debug.Log($"Alpha goal reached once. Trigger entity={otherEntityID}");
        }
    }
}
