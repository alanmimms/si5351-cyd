namespace utilities {

    inline unsigned formatPrettyHz(uint32_t hz, char *bufP, int bufSize) {
        bool haveDigits = false;
        // 0123456789a
        // 100,000,000
        uint32_t divisor = 100*1000*1000;
        int k;

        for (k=0; divisor;) {
            unsigned digit = hz / divisor % 10;

            if (k >= bufSize) return k;

            if (digit || k == 10) {
                haveDigits = true;
                bufP[k++] = '0' + digit;
            } else {
                bufP[k++] = haveDigits ? '0' : ' ';
            }

            if (k % 4 == 3 && k < 11) bufP[k++] = haveDigits ? ',' : ' ';

            divisor /= 10;
            bufP[k] = 0;
        }

        return k;
    }
}
