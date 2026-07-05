2. _sysy_stoptime函数并没有在函数原型中对参数做出要求，但是为什么它的实现里读取了寄存器r0的值呢？

因为在优化的时候把unused-value 删去了，导致stoptime的输出不正确，但是stoptime本身并没有说明要读取这个值呀

文档中提供的库函数声明混淆了“函数”和“宏”的概念，并非stoptime真实的声明。你可以从SysY运行时库的源代码https://gitlab.eduxiji.net/nscscc/compiler2022/-/blob/master/%E5%85%AC%E5%BC%80%E6%A0%B7%E4%BE%8B%E4%B8%8E%E8%BF%90%E8%A1%8C%E6%97%B6%E5%BA%93/sylib.h 中看到，所谓的starttime和stoptime只是两个宏，它们应该被展开成对_sysy_starttime和_sysy_stoptime的函数调用。而这两个函数的声明表示，它们都需要接收一个参数，也就是调用处的行号。所以实际上_sysy_stoptime的原型是要求函数参数的，只不过文档里对stoptime的描述把这个事情掩盖过去了。又因为ARM ABI的规定，第一个参数使用r0传递，所以最终r0的值被读取了。

3. 想问问sysy短路可以出现在if/while外边吗，比如这种：int a = f()&&g();

不能

4. 这个运行时库样例里a[]的数组定义写法合法吗？


文档用C语言写了个伪代码来示意可以这么调用这个函数。根据SysY的语法是不允许这么写的。测试用例里，全没用到这个函数。

5.测试用例的返回值似乎是unsigned char型？
Linux的shell里直接echo $?拿到的返回值是实际返回值的低八位，也就是对结果取模，和某些系统调用对exit code的处理有关；如果大家用的操作系统不具备该特性，记得手动将返回值取模