/**
 * Submits the form of a parameter when the user changes its value. The parameters are marked in
 * C++ in AdminHtmlUtil::renderHandlerParam.
 */
document.addEventListener('change', (event) => {
  if ('submitOnChange' in event.target.dataset) {
    event.target.form.submit();
  }
});
