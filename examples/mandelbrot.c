/* mandelbrot.c - draws the Mandelbrot set in text, using floating point.
 *   run tcc mandelbrot.c -o mandelbrot     (then:  run mandelbrot) */
#include <stdio.h>

int main(void)
{
    const char *shades = " .:-=+*#%@";
    const int width = 78, height = 32, max_steps = 200;
    for (int row = 0; row < height; row++) {
        for (int col = 0; col < width; col++) {
            double cr = -2.2 + 3.0 * col / width;
            double ci = -1.2 + 2.4 * row / height;
            double zr = 0, zi = 0;
            int steps = 0;
            while (steps < max_steps && zr * zr + zi * zi < 4.0) {
                double t = zr * zr - zi * zi + cr;
                zi = 2 * zr * zi + ci;
                zr = t;
                steps++;
            }
            int shade = steps / 3;              /* slow escape: darker */
            putchar(steps == max_steps ? '@' : shades[shade > 8 ? 8 : shade]);
        }
        putchar('\n');
    }
    printf("Compiled and drawn on Kovalen.\n");
    return 0;
}
