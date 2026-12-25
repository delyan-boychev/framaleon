// Winograd F(4x4, 3x3), after Lavin and Gray, "Fast Algorithms for Convolutional Neural Networks".
// Y = A^T [(G g G^T) . (B^T d B)] A for a 6x6 input patch d. G g G^T is computed on the CPU.
// Points 0, +-sqrt(1/2), +-sqrt(2), infinity: half the rounding error of the usual 0, +-1, +-2.
const float R = 1.41421356237;   // sqrt(2)
const float BT[6][6] = float[6][6](
    float[6](1.0, 0.0, -2.5, 0.0, 1.0, 0.0),
    float[6](0.0, 2.0 * R / 3.0, 4.0 / 3.0, -R / 3.0, -2.0 / 3.0, 0.0),
    float[6](0.0, -2.0 * R / 3.0, 4.0 / 3.0, R / 3.0, -2.0 / 3.0, 0.0),
    float[6](0.0, -R / 12.0, -1.0 / 12.0, R / 6.0, 1.0 / 6.0, 0.0),
    float[6](0.0, R / 12.0, -1.0 / 12.0, -R / 6.0, 1.0 / 6.0, 0.0),
    float[6](0.0, 1.0, 0.0, -2.5, 0.0, 1.0));
const float AT[4][6] = float[4][6](
    float[6](1.0, 1.0, 1.0, 1.0, 1.0, 0.0),
    float[6](0.0, R / 2.0, -R / 2.0, R, -R, 0.0),
    float[6](0.0, 0.5, 0.5, 2.0, 2.0, 0.0),
    float[6](0.0, R / 4.0, -R / 4.0, 2.0 * R, -2.0 * R, 1.0));
