package dev.invar;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** Host-independent JVM unit tests for {@link InputMark}. */
public final class InputMarkTest {
    private static int failures;

    private static void expect(String name, Object got, Object want) {
        if (!got.equals(want)) {
            System.err.println("FAIL " + name + ": got=" + got + " want=" + want);
            failures++;
        }
    }

    public static void main(String[] args) {
        List<String> told = new ArrayList<>();
        InputMark.TellWindow tell = (url, gesture, age, seq) -> told.add(url + " " + gesture + " " + age + " " + seq);

        // 1. No input yet: no age, no number.
        InputMark mark = new InputMark();
        expect("no input has no age", mark.age(50), -1L);
        InputMark.Told none = mark.asked(50, tell);

        // 2. A press, a window; a press, a window; one press more. The addresses come last first.
        mark.note(100);
        InputMark.Told first = mark.asked(130, tell);
        mark.note(200);
        InputMark.Told second = mark.asked(205, tell);
        InputMark.Told secondToo = mark.asked(207, tell);
        mark.note(300);
        secondToo.told("c", true);
        second.told("b", true);
        first.told("a", false);
        none.told("n", false);
        expect("each window told with the input it was asked for after", told,
                Arrays.asList("c true 7 2", "b true 5 2", "a false 30 1", "n false -1 0"));

        // 3. What asks now has the last one.
        expect("age of the last", mark.age(304), 4L);
        expect("never less than none", mark.age(299), 0L);

        if (failures > 0) {
            System.err.println("InputMarkTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("InputMarkTest: ok");
    }
}
