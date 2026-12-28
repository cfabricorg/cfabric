module Activations {
    use Math;

    param NONE = 0;
    param RELU = 1;
    param SILU = 2;
    config param activation: int = NONE;

    inline proc activate(z: real(32)): real(32) {
        if activation == NONE then return z;
        else if activation == RELU then return max(z, 0.0:real(32));
        else if activation == SILU then return z / (1.0:real(32) + exp(-z));
    }
}
