use CTypes;
use Activations;

// Separate CUDA pass over the flattened projection output.
export proc apply(y: c_ptr(real(32)), n: int(32)) {
    forall i in 0..<n {
        const z = y[i];
        y[i] = activate(z);
    }
}
